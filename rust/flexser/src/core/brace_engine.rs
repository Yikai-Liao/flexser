// SPDX-License-Identifier: MIT

//! Parameterized delimited-tree engine (`BraceSpec`, `parse_brace_dialect`)
//! synchronized with C++ `core/brace_engine.hpp` (`json`, `json5`, `hjson`).

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::{ScopeKeyGuard, ValueSink};

/// Key syntax mode for delimited brace dialects.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BraceKeyMode {
    /// Strict RFC 8259 double-quoted keys only (`JSON`).
    DoubleQuotedOnly,
    /// Double-quoted, single-quoted, or ECMAScript identifier keys (`JSON5`).
    EcmaIdentOrQuoted,
    /// Double-quoted, single-quoted, or unquoted Hjson keys (`Hjson`).
    HjsonKey,
}

/// Declarative specification for a brace/bracket tree dialect.
#[derive(Clone, Copy, Debug)]
pub struct BraceSpec {
    /// Allows `//` line comments and `/* ... */` block comments.
    pub slash_comments: bool,
    /// Allows `#` line comments.
    pub hash_comments: bool,
    /// Allows `'...'` single-quoted strings.
    pub single_quotes: bool,
    /// Allows `'''...'''` multiline strings.
    pub triple_single_multiline: bool,
    /// Allows trailing commas in arrays and objects.
    pub trailing_comma: bool,
    /// Allows newline separators in place of commas (`Hjson`).
    pub newline_sep: bool,
    /// Allows braceless root object (`Hjson`).
    pub braceless_root: bool,
    /// Allows quoteless string values to end of line (`Hjson`).
    pub quoteless_strings: bool,
    /// Allows `+`, `0x` hex, leading/trailing decimal dot, and `Infinity`/`NaN`.
    pub extended_numbers: bool,
    /// Object key mode.
    pub key_mode: BraceKeyMode,
    /// Enforces unique keys per object scope via `ScopeKeyGuard`.
    pub reject_duplicate_keys: bool,
}

/// Parses `input` under `spec` into `sink`.
pub fn parse_brace_dialect(
    input: &[u8],
    spec: &BraceSpec,
    sink: &mut impl ValueSink,
) -> Result<()> {
    let bytes = if input.starts_with(b"\xEF\xBB\xBF") {
        &input[3..]
    } else {
        input
    };
    let mut p = BraceParser {
        bytes,
        pos: 0,
        depth: 0,
        spec,
    };
    p.skip_trivia()?;
    if p.pos >= p.bytes.len() {
        return Err(Error::new(ErrorCode::UnexpectedEof, p.pos));
    }
    if spec.braceless_root && p.bytes[p.pos] != b'{' && p.bytes[p.pos] != b'[' {
        p.parse_object_body(sink, false)?;
    } else {
        p.parse_value(sink)?;
    }
    p.skip_trivia()?;
    if p.pos != p.bytes.len() {
        return Err(Error::new(ErrorCode::TrailingBytes, p.pos));
    }
    Ok(())
}

struct BraceParser<'a> {
    bytes: &'a [u8],
    pos: usize,
    depth: u32,
    spec: &'a BraceSpec,
}

impl<'a> BraceParser<'a> {
    fn skip_trivia(&mut self) -> Result<bool> {
        let mut saw_nl = false;
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == b'\n' {
                saw_nl = true;
                self.pos += 1;
            } else if matches!(b, b' ' | b'\t' | b'\r')
                || (self.spec.extended_numbers && matches!(b, 0x0B | 0x0C))
            {
                self.pos += 1;
            } else if self.spec.hash_comments && b == b'#' {
                while self.pos < self.bytes.len() && self.bytes[self.pos] != b'\n' {
                    self.pos += 1;
                }
            } else if self.spec.slash_comments && b == b'/' && self.pos + 1 < self.bytes.len() {
                if self.bytes[self.pos + 1] == b'/' {
                    self.pos += 2;
                    while self.pos < self.bytes.len() && self.bytes[self.pos] != b'\n' {
                        self.pos += 1;
                    }
                } else if self.bytes[self.pos + 1] == b'*' {
                    let start = self.pos;
                    self.pos += 2;
                    let mut closed = false;
                    while self.pos + 1 < self.bytes.len() {
                        if self.bytes[self.pos] == b'\n' {
                            saw_nl = true;
                        }
                        if self.bytes[self.pos] == b'*' && self.bytes[self.pos + 1] == b'/' {
                            self.pos += 2;
                            closed = true;
                            break;
                        }
                        self.pos += 1;
                    }
                    if !closed {
                        return Err(Error::new(ErrorCode::UnexpectedEof, start));
                    }
                } else {
                    break;
                }
            } else {
                break;
            }
        }
        Ok(saw_nl)
    }

    fn parse_value(&mut self, sink: &mut impl ValueSink) -> Result<()> {
        let _ = self.skip_trivia()?;
        let b = *self
            .bytes
            .get(self.pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos))?;
        match b {
            b'{' => {
                if self.depth >= 512 {
                    return Err(Error::new(ErrorCode::DepthLimitExceeded, self.pos));
                }
                self.depth += 1;
                self.pos += 1;
                self.parse_object_body(sink, true)?;
                self.depth -= 1;
                Ok(())
            }
            b'[' => {
                if self.depth >= 512 {
                    return Err(Error::new(ErrorCode::DepthLimitExceeded, self.pos));
                }
                self.depth += 1;
                self.pos += 1;
                self.parse_array_body(sink)?;
                self.depth -= 1;
                Ok(())
            }
            b'"' => {
                let s = self.read_quoted(b'"')?;
                sink.on_str(&s)
            }
            b'\'' if self.spec.single_quotes => {
                if self.spec.triple_single_multiline
                    && self.bytes.get(self.pos..self.pos + 3) == Some(b"'''")
                {
                    let s = self.read_triple_single()?;
                    sink.on_str(&s)
                } else {
                    let s = self.read_quoted(b'\'')?;
                    sink.on_str(&s)
                }
            }
            _ => self.parse_scalar(sink),
        }
    }

    fn parse_object_body(&mut self, sink: &mut impl ValueSink, braced: bool) -> Result<()> {
        let tok = sink.begin_object()?;
        let mut guard = ScopeKeyGuard::new();
        let mut pairs = 0u32;
        loop {
            let _ = self.skip_trivia()?;
            if braced {
                if self.pos >= self.bytes.len() {
                    return Err(Error::new(ErrorCode::UnexpectedEof, self.pos));
                }
                if self.bytes[self.pos] == b'}' {
                    self.pos += 1;
                    break;
                }
            } else if self.pos >= self.bytes.len() {
                break;
            }
            let key_off = self.pos;
            let key = self.read_key()?;
            if self.spec.reject_duplicate_keys {
                guard.insert_unique(&key, key_off)?;
            }
            let _ = self.skip_trivia()?;
            if self.bytes.get(self.pos) != Some(&b':') {
                return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
            }
            self.pos += 1;
            sink.on_key(&key)?;
            self.parse_value(sink)?;
            pairs += 1;
            let saw_nl = self.skip_trivia()?;
            if self.bytes.get(self.pos) == Some(&b',') {
                self.pos += 1;
                let _ = self.skip_trivia()?;
                if !self.spec.trailing_comma && braced && self.bytes.get(self.pos) == Some(&b'}') {
                    return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                }
            } else if braced && self.bytes.get(self.pos) == Some(&b'}') {
            } else if !braced && self.pos >= self.bytes.len() {
                break;
            } else if !(self.spec.newline_sep && saw_nl) {
                return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
            }
        }
        sink.end_object(tok, pairs)
    }

    fn parse_array_body(&mut self, sink: &mut impl ValueSink) -> Result<()> {
        let tok = sink.begin_array()?;
        let mut count = 0u32;
        loop {
            let _ = self.skip_trivia()?;
            if self.pos >= self.bytes.len() {
                return Err(Error::new(ErrorCode::UnexpectedEof, self.pos));
            }
            if self.bytes[self.pos] == b']' {
                self.pos += 1;
                break;
            }
            self.parse_value(sink)?;
            count += 1;
            let saw_nl = self.skip_trivia()?;
            if self.bytes.get(self.pos) == Some(&b',') {
                self.pos += 1;
                let _ = self.skip_trivia()?;
                if !self.spec.trailing_comma && self.bytes.get(self.pos) == Some(&b']') {
                    return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                }
            } else if self.bytes.get(self.pos) == Some(&b']') {
            } else if !(self.spec.newline_sep && saw_nl) {
                return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
            }
        }
        sink.end_array(tok, count)
    }

    fn read_key(&mut self) -> Result<String> {
        let b = *self
            .bytes
            .get(self.pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos))?;
        if b == b'"' {
            return self.read_quoted(b'"');
        }
        if b == b'\'' && self.spec.single_quotes {
            return self.read_quoted(b'\'');
        }
        match self.spec.key_mode {
            BraceKeyMode::DoubleQuotedOnly => Err(Error::new(ErrorCode::InvalidSyntax, self.pos)),
            BraceKeyMode::EcmaIdentOrQuoted => {
                if !(b.is_ascii_alphabetic() || b == b'_' || b == b'$') {
                    return Err(Error::new(ErrorCode::InvalidSyntax, self.pos));
                }
                let start = self.pos;
                self.pos += 1;
                while let Some(&c) = self.bytes.get(self.pos) {
                    if c.is_ascii_alphanumeric() || c == b'_' || c == b'$' {
                        self.pos += 1;
                    } else {
                        break;
                    }
                }
                Ok(String::from_utf8_lossy(&self.bytes[start..self.pos]).into_owned())
            }
            BraceKeyMode::HjsonKey => {
                let start = self.pos;
                while let Some(&c) = self.bytes.get(self.pos) {
                    if matches!(
                        c,
                        b':' | b' ' | b'\t' | b'\r' | b'\n' | b',' | b'{' | b'}' | b'[' | b']'
                    ) {
                        break;
                    }
                    self.pos += 1;
                }
                if self.pos == start {
                    return Err(Error::new(ErrorCode::InvalidSyntax, start));
                }
                Ok(std::str::from_utf8(&self.bytes[start..self.pos])
                    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?
                    .to_owned())
            }
        }
    }

    fn read_triple_single(&mut self) -> Result<String> {
        let start_pos = self.pos;
        self.pos += 3;
        if self.bytes.get(self.pos) == Some(&b'\n') {
            self.pos += 1;
        } else if self.bytes.get(self.pos..self.pos + 2) == Some(b"\r\n") {
            self.pos += 2;
        }
        let body_start = self.pos;
        while self.pos + 3 <= self.bytes.len() {
            if &self.bytes[self.pos..self.pos + 3] == b"'''" {
                let raw = std::str::from_utf8(&self.bytes[body_start..self.pos])
                    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, body_start))?;
                self.pos += 3;
                return Ok(raw.trim_end_matches(['\r', '\n']).to_owned());
            }
            self.pos += 1;
        }
        Err(Error::new(ErrorCode::UnexpectedEof, start_pos))
    }

    fn read_quoted(&mut self, delim: u8) -> Result<String> {
        let open = self.pos;
        self.pos += 1;
        let mut out = Vec::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b == delim {
                self.pos += 1;
                return String::from_utf8(out)
                    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, open));
            }
            if b < 0x20 && !(self.spec.single_quotes && b == b'\t') {
                return Err(Error::new(ErrorCode::InvalidEscape, self.pos));
            }
            if b == b'\\' {
                self.pos += 1;
                let esc = *self
                    .bytes
                    .get(self.pos)
                    .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos))?;
                self.pos += 1;
                match esc {
                    b'"' | b'\\' | b'/' => out.push(esc),
                    b'\'' if self.spec.single_quotes => out.push(b'\''),
                    b'b' => out.push(0x08),
                    b'f' => out.push(0x0C),
                    b'n' => out.push(b'\n'),
                    b'r' => out.push(b'\r'),
                    b't' => out.push(b'\t'),
                    b'v' if self.spec.extended_numbers => out.push(0x0B),
                    b'0' if self.spec.extended_numbers => out.push(0),
                    b'x' if self.spec.extended_numbers => {
                        let h = self.read_hex_n(2)?;
                        let mut buf = [0u8; 4];
                        let ch = char::from_u32(h)
                            .ok_or_else(|| Error::new(ErrorCode::InvalidEscape, self.pos))?;
                        out.extend_from_slice(ch.encode_utf8(&mut buf).as_bytes());
                    }
                    b'u' => {
                        let hi = self.read_hex_n(4)?;
                        let cp = if (0xD800..=0xDBFF).contains(&hi) {
                            if self.bytes.get(self.pos..self.pos + 2) != Some(b"\\u") {
                                return Err(Error::new(ErrorCode::InvalidUtf8, self.pos));
                            }
                            self.pos += 2;
                            let lo = self.read_hex_n(4)?;
                            if !(0xDC00..=0xDFFF).contains(&lo) {
                                return Err(Error::new(ErrorCode::InvalidUtf8, self.pos));
                            }
                            0x10000 + (((hi - 0xD800) << 10) | (lo - 0xDC00))
                        } else if (0xDC00..=0xDFFF).contains(&hi) {
                            return Err(Error::new(ErrorCode::InvalidUtf8, self.pos));
                        } else {
                            hi
                        };
                        let ch = char::from_u32(cp)
                            .ok_or_else(|| Error::new(ErrorCode::InvalidUtf8, self.pos))?;
                        let mut buf = [0u8; 4];
                        out.extend_from_slice(ch.encode_utf8(&mut buf).as_bytes());
                    }
                    b'\n' if self.spec.single_quotes => {}
                    b'\r' if self.spec.single_quotes => {
                        if self.bytes.get(self.pos) == Some(&b'\n') {
                            self.pos += 1;
                        }
                    }
                    _ => return Err(Error::new(ErrorCode::InvalidEscape, self.pos - 1)),
                }
            } else {
                out.push(b);
                self.pos += 1;
            }
        }
        Err(Error::new(ErrorCode::UnexpectedEof, open))
    }

    fn read_hex_n(&mut self, n: usize) -> Result<u32> {
        let mut v = 0u32;
        for _ in 0..n {
            let b = *self
                .bytes
                .get(self.pos)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, self.pos))?;
            self.pos += 1;
            let d = match b {
                b'0'..=b'9' => u32::from(b - b'0'),
                b'a'..=b'f' => u32::from(b - b'a' + 10),
                b'A'..=b'F' => u32::from(b - b'A' + 10),
                _ => return Err(Error::new(ErrorCode::InvalidEscape, self.pos - 1)),
            };
            v = (v << 4) | d;
        }
        Ok(v)
    }

    fn parse_scalar(&mut self, sink: &mut impl ValueSink) -> Result<()> {
        let start = self.pos;
        if self.spec.quoteless_strings {
            let mut end = self.pos;
            while end < self.bytes.len() && !matches!(self.bytes[end], b'\n' | b'\r') {
                end += 1;
            }
            let mut tok_end = self.pos;
            while tok_end < self.bytes.len()
                && !matches!(
                    self.bytes[tok_end],
                    b',' | b'}' | b']' | b' ' | b'\t' | b'\r' | b'\n'
                )
            {
                tok_end += 1;
            }
            let tok = std::str::from_utf8(&self.bytes[start..tok_end])
                .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?;
            let after_ws = {
                let mut q = tok_end;
                while q < end && matches!(self.bytes[q], b' ' | b'\t') {
                    q += 1;
                }
                q == end || matches!(self.bytes.get(q), Some(b',' | b'}' | b']' | b'#'))
            };
            if after_ws {
                match tok {
                    "null" => {
                        self.pos = tok_end;
                        return sink.on_null();
                    }
                    "true" => {
                        self.pos = tok_end;
                        return sink.on_bool(true);
                    }
                    "false" => {
                        self.pos = tok_end;
                        return sink.on_bool(false);
                    }
                    _ => {
                        if let Ok(iv) = tok.parse::<i64>() {
                            self.pos = tok_end;
                            return sink.on_i64(iv);
                        }
                        if let Ok(fv) = tok.parse::<f64>()
                            && fv.is_finite()
                        {
                            self.pos = tok_end;
                            return sink.on_f64(fv);
                        }
                    }
                }
            }
            let s = std::str::from_utf8(&self.bytes[start..end])
                .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?
                .trim_end_matches([' ', '\t']);
            self.pos = end;
            return sink.on_str(s);
        }

        while let Some(&b) = self.bytes.get(self.pos) {
            if matches!(b, b',' | b'}' | b']' | b' ' | b'\t' | b'\r' | b'\n' | b'/') {
                break;
            }
            self.pos += 1;
        }
        let tok = std::str::from_utf8(&self.bytes[start..self.pos])
            .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?;
        match tok {
            "null" => sink.on_null(),
            "true" => sink.on_bool(true),
            "false" => sink.on_bool(false),
            "Infinity" | "+Infinity" if self.spec.extended_numbers => sink.on_f64(f64::INFINITY),
            "-Infinity" if self.spec.extended_numbers => sink.on_f64(f64::NEG_INFINITY),
            "NaN" | "+NaN" | "-NaN" if self.spec.extended_numbers => sink.on_f64(f64::NAN),
            _ => {
                if self.spec.extended_numbers {
                    let clean = tok.strip_prefix('+').unwrap_or(tok);
                    let (neg, hex_part) = if let Some(rest) = clean.strip_prefix('-') {
                        (true, rest)
                    } else {
                        (false, clean)
                    };
                    if let Some(hx) = hex_part
                        .strip_prefix("0x")
                        .or_else(|| hex_part.strip_prefix("0X"))
                    {
                        let uv = i64::from_str_radix(hx, 16)
                            .map_err(|_| Error::new(ErrorCode::InvalidNumber, start))?;
                        return sink.on_i64(if neg { -uv } else { uv });
                    }
                } else {
                    validate_rfc8259_number(tok.as_bytes(), start)?;
                }
                if !tok.contains(['.', 'e', 'E'])
                    && let Ok(iv) = tok.strip_prefix('+').unwrap_or(tok).parse::<i64>()
                {
                    return sink.on_i64(iv);
                }
                let fv: f64 = tok
                    .strip_prefix('+')
                    .unwrap_or(tok)
                    .parse()
                    .map_err(|_| Error::new(ErrorCode::InvalidNumber, start))?;
                if !self.spec.extended_numbers && !fv.is_finite() {
                    return Err(Error::new(ErrorCode::InvalidNumber, start));
                }
                sink.on_f64(fv)
            }
        }
    }
}

fn validate_rfc8259_number(b: &[u8], off: usize) -> Result<()> {
    if b.is_empty() {
        return Err(Error::new(ErrorCode::InvalidNumber, off));
    }
    let mut i = usize::from(b[0] == b'-');
    if i >= b.len() {
        return Err(Error::new(ErrorCode::InvalidNumber, off));
    }
    if b[i] == b'0' {
        i += 1;
        if i < b.len() && b[i].is_ascii_digit() {
            return Err(Error::new(ErrorCode::InvalidNumber, off));
        }
    } else if b[i].is_ascii_digit() {
        while i < b.len() && b[i].is_ascii_digit() {
            i += 1;
        }
    } else {
        return Err(Error::new(ErrorCode::InvalidNumber, off));
    }
    if i < b.len() && b[i] == b'.' {
        i += 1;
        if i >= b.len() || !b[i].is_ascii_digit() {
            return Err(Error::new(ErrorCode::InvalidNumber, off));
        }
        while i < b.len() && b[i].is_ascii_digit() {
            i += 1;
        }
    }
    if i < b.len() && matches!(b[i], b'e' | b'E') {
        i += 1;
        if i < b.len() && matches!(b[i], b'+' | b'-') {
            i += 1;
        }
        if i >= b.len() || !b[i].is_ascii_digit() {
            return Err(Error::new(ErrorCode::InvalidNumber, off));
        }
        while i < b.len() && b[i].is_ascii_digit() {
            i += 1;
        }
    }
    if i != b.len() {
        return Err(Error::new(ErrorCode::InvalidNumber, off));
    }
    Ok(())
}
