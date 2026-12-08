// SPDX-License-Identifier: MIT

//! Zero-staging single-pass RFC 8259 `JsonCursor` with an internal LIFO escape stack
//! (the Rust realization of `flexser`'s `ScopeKeyGuard`).

use fearless_simd::Level;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::simd_scan::{find_string_stop, skip_ws};

/// Maximum default structural nesting depth.
pub const DEFAULT_MAX_DEPTH: u32 = 512;

#[inline(always)]
pub(crate) fn default_level() -> Level {
    Level::new()
}

/// Zero-copy string view when unescaped in the input, or borrowed from the
/// cursor's LIFO escape stack when backslash escapes were decoded.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StrVal<'de, 'a> {
    /// Unescaped slice directly into the input `'de` buffer.
    Borrowed(&'de str),
    /// Unescaped UTF-8 decoded into the cursor's internal LIFO scratch stack.
    Unescaped(&'a str),
}

impl<'de, 'a> StrVal<'de, 'a> {
    /// Borrows the underlying UTF-8 `&str` regardless of storage origin.
    #[inline(always)]
    pub const fn as_str(&self) -> &str {
        match *self {
            Self::Borrowed(s) => s,
            Self::Unescaped(s) => s,
        }
    }
}

/// Single-pass zero-allocation RFC 8259 JSON cursor owning a reusable LIFO
/// escape buffer across arbitrarily nested objects and NDJSON lines.
pub struct JsonCursor<'de, 's> {
    bytes: &'de [u8],
    pos: usize,
    depth: u32,
    max_depth: u32,
    level: Level,
    scratch: &'s mut Vec<u8>,
}

impl<'de, 's> JsonCursor<'de, 's> {
    /// Creates a new [`JsonCursor`] over `bytes` using `scratch` for escaped strings.
    #[inline]
    pub fn new(bytes: &'de [u8], scratch: &'s mut Vec<u8>) -> Self {
        Self::with_level(bytes, scratch, default_level())
    }

    /// Creates a new [`JsonCursor`] reusing a pre-detected SIMD [`Level`].
    #[inline(always)]
    pub fn with_level(bytes: &'de [u8], scratch: &'s mut Vec<u8>, level: Level) -> Self {
        scratch.clear();
        Self {
            bytes,
            pos: 0,
            depth: 0,
            max_depth: DEFAULT_MAX_DEPTH,
            level,
            scratch,
        }
    }

    /// Current byte offset in the input stream.
    #[inline(always)]
    pub const fn position(&self) -> usize {
        self.pos
    }

    /// Verifies that only optional RFC 8259 whitespace remains in the buffer.
    #[inline]
    pub fn finish(&mut self) -> Result<()> {
        self.pos = skip_ws(self.bytes, self.pos);
        if self.pos != self.bytes.len() {
            return Err(Error::new(ErrorCode::TrailingBytes, self.pos));
        }
        Ok(())
    }

    /// Peeks the next non-whitespace byte without consuming it.
    #[inline(always)]
    pub fn peek_ws(&mut self) -> Result<u8> {
        self.pos = skip_ws(self.bytes, self.pos);
        self.bytes
            .get(self.pos)
            .copied()
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos))
    }

    #[inline(always)]
    fn enter_depth(&mut self) -> Result<()> {
        if self.depth >= self.max_depth {
            return Err(Error::new(ErrorCode::DepthLimitExceeded, self.pos));
        }
        self.depth += 1;
        Ok(())
    }

    #[inline(always)]
    fn leave_depth(&mut self) {
        self.depth -= 1;
    }

    /// Reads a strictly unescaped borrowed `&'de str`, failing with
    /// [`ErrorCode::UnbufferedEscapeInView`] if any backslash escape is encountered.
    #[inline]
    pub fn read_borrowed_str(&mut self) -> Result<&'de str> {
        let b = self.peek_ws()?;
        if b != b'"' {
            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
        }
        self.pos += 1;
        let start = self.pos;
        let rel = find_string_stop(self.level, &self.bytes[start..]);
        let stop = start + rel;
        if stop >= self.bytes.len() {
            return Err(Error::new(ErrorCode::UnexpectedEof, self.bytes.len()));
        }
        match self.bytes[stop] {
            b'"' => {
                self.pos = stop + 1;
                std::str::from_utf8(&self.bytes[start..stop])
                    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))
            }
            b'\\' => Err(Error::new(ErrorCode::UnbufferedEscapeInView, stop)),
            _ => Err(Error::new(ErrorCode::InvalidEscape, stop)),
        }
    }

    /// Reads a JSON string zero-copy when unescaped, or decodes escapes onto the
    /// cursor's internal scratch buffer without per-string heap allocation.
    #[inline]
    pub fn read_str(&mut self) -> Result<StrVal<'de, '_>> {
        let b = self.peek_ws()?;
        if b != b'"' {
            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
        }
        self.pos += 1;
        let start = self.pos;
        let rel = find_string_stop(self.level, &self.bytes[start..]);
        let stop = start + rel;
        if stop >= self.bytes.len() {
            return Err(Error::new(ErrorCode::UnexpectedEof, self.bytes.len()));
        }
        if self.bytes[stop] == b'"' {
            self.pos = stop + 1;
            let s = std::str::from_utf8(&self.bytes[start..stop])
                .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?;
            return Ok(StrVal::Borrowed(s));
        }
        if self.bytes[stop] < 0x20 {
            return Err(Error::new(ErrorCode::InvalidEscape, stop));
        }
        let mark = self.scratch.len();
        let end = self.decode_escaped_into_scratch(start, stop, mark)?;
        let s = std::str::from_utf8(&self.scratch[mark..end])
            .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?;
        Ok(StrVal::Unescaped(s))
    }

    fn decode_escaped_into_scratch(
        &mut self,
        start: usize,
        first_stop: usize,
        mark: usize,
    ) -> Result<usize> {
        let _ = std::str::from_utf8(&self.bytes[start..first_stop])
            .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?;
        self.scratch.truncate(mark);
        self.scratch
            .extend_from_slice(&self.bytes[start..first_stop]);
        let mut p = first_stop;

        loop {
            if p >= self.bytes.len() {
                self.scratch.truncate(mark);
                return Err(Error::new(ErrorCode::UnexpectedEof, p));
            }
            match self.bytes[p] {
                b'"' => {
                    self.pos = p + 1;
                    return Ok(self.scratch.len());
                }
                b'\\' => {
                    p += 1;
                    if p >= self.bytes.len() {
                        self.scratch.truncate(mark);
                        return Err(Error::new(ErrorCode::UnexpectedEof, p));
                    }
                    match self.bytes[p] {
                        b'"' => {
                            self.scratch.push(b'"');
                            p += 1;
                        }
                        b'\\' => {
                            self.scratch.push(b'\\');
                            p += 1;
                        }
                        b'/' => {
                            self.scratch.push(b'/');
                            p += 1;
                        }
                        b'b' => {
                            self.scratch.push(0x08);
                            p += 1;
                        }
                        b'f' => {
                            self.scratch.push(0x0C);
                            p += 1;
                        }
                        b'n' => {
                            self.scratch.push(b'\n');
                            p += 1;
                        }
                        b'r' => {
                            self.scratch.push(b'\r');
                            p += 1;
                        }
                        b't' => {
                            self.scratch.push(b'\t');
                            p += 1;
                        }
                        b'u' => {
                            p += 1;
                            let hi = parse_hex4(self.bytes, p)?;
                            p += 4;
                            let codepoint = if (0xD800..=0xDBFF).contains(&hi) {
                                if p + 6 > self.bytes.len()
                                    || self.bytes[p] != b'\\'
                                    || self.bytes[p + 1] != b'u'
                                {
                                    self.scratch.truncate(mark);
                                    return Err(Error::new(ErrorCode::InvalidUtf8, p));
                                }
                                let lo = parse_hex4(self.bytes, p + 2)?;
                                if !(0xDC00..=0xDFFF).contains(&lo) {
                                    self.scratch.truncate(mark);
                                    return Err(Error::new(ErrorCode::InvalidUtf8, p));
                                }
                                p += 6;
                                0x10000 + (((hi as u32 - 0xD800) << 10) | (lo as u32 - 0xDC00))
                            } else if (0xDC00..=0xDFFF).contains(&hi) {
                                self.scratch.truncate(mark);
                                return Err(Error::new(ErrorCode::InvalidUtf8, p - 4));
                            } else {
                                hi as u32
                            };
                            let ch = char::from_u32(codepoint)
                                .ok_or_else(|| Error::new(ErrorCode::InvalidUtf8, p))?;
                            let mut utf8 = [0u8; 4];
                            self.scratch
                                .extend_from_slice(ch.encode_utf8(&mut utf8).as_bytes());
                        }
                        _ => {
                            self.scratch.truncate(mark);
                            return Err(Error::new(ErrorCode::InvalidEscape, p));
                        }
                    }
                    let rel = find_string_stop(self.level, &self.bytes[p..]);
                    if rel > 0 {
                        let _ = std::str::from_utf8(&self.bytes[p..p + rel])
                            .map_err(|_| Error::new(ErrorCode::InvalidUtf8, p))?;
                        self.scratch.extend_from_slice(&self.bytes[p..p + rel]);
                        p += rel;
                    }
                }
                b if b < 0x20 => {
                    self.scratch.truncate(mark);
                    return Err(Error::new(ErrorCode::InvalidEscape, p));
                }
                _ => unreachable!("find_string_stop stops only at quote, backslash, or < 0x20"),
            }
        }
    }

    /// Reads an exact `bool` (`true` or `false`).
    #[inline]
    pub fn read_bool(&mut self) -> Result<bool> {
        let _ = self.peek_ws()?;
        let rem = &self.bytes[self.pos..];
        if rem.starts_with(b"true") {
            self.pos += 4;
            Ok(true)
        } else if rem.starts_with(b"false") {
            self.pos += 5;
            Ok(false)
        } else {
            Err(Error::new(ErrorCode::InvalidSyntax, self.pos))
        }
    }

    /// Reads a JSON `null` literal.
    #[inline]
    pub fn read_null(&mut self) -> Result<()> {
        let _ = self.peek_ws()?;
        if self.bytes[self.pos..].starts_with(b"null") {
            self.pos += 4;
            Ok(())
        } else {
            Err(Error::new(ErrorCode::InvalidSyntax, self.pos))
        }
    }

    /// Reads an unsigned 64-bit integer strictly per RFC 8259.
    #[inline]
    pub fn read_u64(&mut self) -> Result<u64> {
        let first = self.peek_ws()?;
        let start = self.pos;
        if first == b'0' {
            self.pos += 1;
            if let Some(&next) = self.bytes.get(self.pos)
                && (next.is_ascii_digit() || next == b'.' || next == b'e' || next == b'E')
            {
                return Err(Error::new(ErrorCode::InvalidNumber, start));
            }
            return Ok(0);
        }
        if !first.is_ascii_digit() {
            return Err(Error::new(ErrorCode::InvalidNumber, start));
        }
        let mut acc = (first - b'0') as u64;
        self.pos += 1;
        while let Some(&b) = self.bytes.get(self.pos) {
            if b.is_ascii_digit() {
                acc = acc
                    .checked_mul(10)
                    .and_then(|v| v.checked_add((b - b'0') as u64))
                    .ok_or_else(|| Error::new(ErrorCode::InvalidNumber, start))?;
                self.pos += 1;
            } else if b == b'.' || b == b'e' || b == b'E' {
                return Err(Error::new(ErrorCode::InvalidNumber, self.pos));
            } else {
                break;
            }
        }
        Ok(acc)
    }

    /// Reads an unsigned 32-bit integer strictly per RFC 8259.
    #[inline]
    pub fn read_u32(&mut self) -> Result<u32> {
        let start = self.pos;
        let v = self.read_u64()?;
        u32::try_from(v).map_err(|_| Error::new(ErrorCode::InvalidNumber, start))
    }

    /// Reads a signed 64-bit integer or `f64` number token, validating strict RFC 8259 grammar.
    pub fn read_number_f64(&mut self) -> Result<(Option<i64>, f64)> {
        let _ = self.peek_ws()?;
        let start = self.pos;
        let mut p = start;
        let neg = if self.bytes.get(p) == Some(&b'-') {
            p += 1;
            true
        } else {
            false
        };
        let int_first = *self
            .bytes
            .get(p)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, p))?;
        if int_first == b'0' {
            p += 1;
            if self.bytes.get(p).is_some_and(|b| b.is_ascii_digit()) {
                return Err(Error::new(ErrorCode::InvalidNumber, start));
            }
        } else if int_first.is_ascii_digit() {
            p += 1;
            while self.bytes.get(p).is_some_and(|b| b.is_ascii_digit()) {
                p += 1;
            }
        } else {
            return Err(Error::new(ErrorCode::InvalidNumber, start));
        }

        let mut is_float = false;
        if self.bytes.get(p) == Some(&b'.') {
            is_float = true;
            p += 1;
            if !self.bytes.get(p).is_some_and(|b| b.is_ascii_digit()) {
                return Err(Error::new(ErrorCode::InvalidNumber, p));
            }
            while self.bytes.get(p).is_some_and(|b| b.is_ascii_digit()) {
                p += 1;
            }
        }
        if matches!(self.bytes.get(p), Some(b'e' | b'E')) {
            is_float = true;
            p += 1;
            if matches!(self.bytes.get(p), Some(b'+' | b'-')) {
                p += 1;
            }
            if !self.bytes.get(p).is_some_and(|b| b.is_ascii_digit()) {
                return Err(Error::new(ErrorCode::InvalidNumber, p));
            }
            while self.bytes.get(p).is_some_and(|b| b.is_ascii_digit()) {
                p += 1;
            }
        }

        let raw = std::str::from_utf8(&self.bytes[start..p])
            .map_err(|_| Error::new(ErrorCode::InvalidNumber, start))?;
        self.pos = p;
        let int_opt = if !is_float && !(neg && int_first == b'0') {
            raw.parse::<i64>().ok()
        } else {
            None
        };
        let flt = raw
            .parse::<f64>()
            .map_err(|_| Error::new(ErrorCode::InvalidNumber, start))?;
        if !flt.is_finite() {
            return Err(Error::new(ErrorCode::InvalidNumber, start));
        }
        Ok((int_opt, flt))
    }

    /// Streams key-value fields of `{ "k": v, ... }` with automatic LIFO scratch
    /// rewind after every field (`ScopeKeyGuard` semantics — zero nested borrow friction).
    #[inline]
    pub fn read_object(
        &mut self,
        mut on_field: impl FnMut(&str, &mut Self) -> Result<()>,
    ) -> Result<()> {
        let b = self.peek_ws()?;
        if b != b'{' {
            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
        }
        self.enter_depth()?;
        self.pos += 1;
        let next = match self.peek_ws() {
            Ok(ch) => ch,
            Err(e) => {
                self.leave_depth();
                return Err(e);
            }
        };
        if next == b'}' {
            self.pos += 1;
            self.leave_depth();
            return Ok(());
        }

        let res = (|| {
            loop {
                let mark = self.scratch.len();
                let key_pos = self.pos;
                if let Ok(key) = self.read_borrowed_str() {
                    if self.peek_ws()? != b':' {
                        return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                    }
                    self.pos += 1;
                    on_field(key, self)?;
                } else {
                    self.pos = key_pos;
                    let key_owned = self.read_str()?.as_str().to_owned();
                    self.scratch.truncate(mark);
                    if self.peek_ws()? != b':' {
                        return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                    }
                    self.pos += 1;
                    on_field(&key_owned, self)?;
                }
                self.scratch.truncate(mark);

                match self.peek_ws()? {
                    b',' => {
                        self.pos += 1;
                        if self.peek_ws()? == b'}' {
                            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                        }
                    }
                    b'}' => {
                        self.pos += 1;
                        return Ok(());
                    }
                    _ => return Err(Error::new(ErrorCode::InvalidSyntax, self.pos)),
                }
            }
        })();
        self.leave_depth();
        res
    }

    /// Streams elements of `[ e0, e1, ... ]` rejecting trailing commas.
    #[inline]
    pub fn read_array(&mut self, mut on_elem: impl FnMut(&mut Self) -> Result<()>) -> Result<()> {
        let b = self.peek_ws()?;
        if b != b'[' {
            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
        }
        self.enter_depth()?;
        self.pos += 1;
        let next = match self.peek_ws() {
            Ok(ch) => ch,
            Err(e) => {
                self.leave_depth();
                return Err(e);
            }
        };
        if next == b']' {
            self.pos += 1;
            self.leave_depth();
            return Ok(());
        }

        let res = (|| {
            loop {
                let mark = self.scratch.len();
                on_elem(self)?;
                self.scratch.truncate(mark);
                match self.peek_ws()? {
                    b',' => {
                        self.pos += 1;
                        if self.peek_ws()? == b']' {
                            return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                        }
                    }
                    b']' => {
                        self.pos += 1;
                        return Ok(());
                    }
                    _ => return Err(Error::new(ErrorCode::InvalidSyntax, self.pos)),
                }
            }
        })();
        self.leave_depth();
        res
    }

    /// Validates and skips one arbitrary JSON value in O(|value|) with zero heap allocations.
    pub fn skip_value(&mut self) -> Result<()> {
        let mark = self.scratch.len();
        let res = match self.peek_ws()? {
            b'"' => {
                let _ = self.read_str()?;
                Ok(())
            }
            b'{' => self.read_object(|_k, c| c.skip_value()),
            b'[' => self.read_array(|c| c.skip_value()),
            b't' | b'f' => {
                let _ = self.read_bool()?;
                Ok(())
            }
            b'n' => self.read_null(),
            b'-' | b'0'..=b'9' => {
                let _ = self.read_number_f64()?;
                Ok(())
            }
            _ => Err(Error::new(ErrorCode::InvalidSyntax, self.pos)),
        };
        self.scratch.truncate(mark);
        res
    }
}

#[inline(always)]
fn hex_nibble(b: u8) -> Option<u16> {
    match b {
        b'0'..=b'9' => Some((b - b'0') as u16),
        b'a'..=b'f' => Some((b - b'a' + 10) as u16),
        b'A'..=b'F' => Some((b - b'A' + 10) as u16),
        _ => None,
    }
}

#[inline]
fn parse_hex4(bytes: &[u8], offset: usize) -> Result<u16> {
    if offset + 4 > bytes.len() {
        return Err(Error::new(ErrorCode::UnexpectedEof, offset));
    }
    let n0 =
        hex_nibble(bytes[offset]).ok_or_else(|| Error::new(ErrorCode::InvalidEscape, offset))?;
    let n1 = hex_nibble(bytes[offset + 1])
        .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, offset + 1))?;
    let n2 = hex_nibble(bytes[offset + 2])
        .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, offset + 2))?;
    let n3 = hex_nibble(bytes[offset + 3])
        .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, offset + 3))?;
    Ok((n0 << 12) | (n1 << 8) | (n2 << 4) | n3)
}
