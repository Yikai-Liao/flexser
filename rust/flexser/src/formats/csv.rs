// SPDX-License-Identifier: MIT

//! RFC 4180 CSV and custom ASCII-delimited tabular wire grammar over `core::wire` and `core::model`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{Document, Format, KeyOrder, ValueSink, WireSpan};
use crate::core::wire::{
    DEFAULT_MAX_DEPTH, DoubledQuoted, EmitText, ReadScan, ReadWire, parse_wire_into, validate_wire,
};

/// Configurable ASCII delimiter and header-row interpretation for RFC 4180 tabular streams.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ParseOptions {
    /// Single-byte ASCII field delimiter other than `'"'`, `'\r'`, or `'\n'` (default `b','`).
    pub delimiter: u8,
    /// Interpret the first row as object field names (`true`) or parse as array-of-arrays (`false`).
    pub has_header: bool,
}

impl Default for ParseOptions {
    #[inline]
    fn default() -> Self {
        Self {
            delimiter: b',',
            has_header: true,
        }
    }
}

struct HeaderCols<'a> {
    inline: [DoubledQuoted<'a>; 32],
    len: usize,
    spill: Vec<DoubledQuoted<'a>>,
}

impl<'a> HeaderCols<'a> {
    #[inline]
    fn new() -> Self {
        let empty = DoubledQuoted::Clean(WireSpan::new(&[], 0));
        Self {
            inline: [empty; 32],
            len: 0,
            spill: Vec::new(),
        }
    }

    #[inline]
    fn push(&mut self, col: DoubledQuoted<'a>) {
        if self.spill.is_empty() {
            if self.len < self.inline.len() {
                self.inline[self.len] = col;
                self.len += 1;
                return;
            }
            self.spill.reserve(self.inline.len() * 2);
            self.spill.extend_from_slice(&self.inline);
        }
        self.spill.push(col);
    }

    #[inline]
    fn count(&self) -> usize {
        if self.spill.is_empty() {
            self.len
        } else {
            self.spill.len()
        }
    }

    #[inline]
    fn get(&self, idx: usize) -> DoubledQuoted<'a> {
        if self.spill.is_empty() {
            self.inline[idx]
        } else {
            self.spill[idx]
        }
    }
}

#[inline]
fn scan_cell<'a>(scan: &mut ReadScan<'a>, delim: u8) -> Result<(DoubledQuoted<'a>, usize, bool)> {
    let cell_off = scan.pos;
    let field = if scan.peek() == Some(0x22) {
        scan.scan_doubled_quoted(0x22, "unclosed quoted CSV cell")?
    } else {
        DoubledQuoted::Clean(scan.scan_delimited_bare(
            delim,
            0x22,
            "unescaped quote inside bare CSV cell",
        )?)
    };
    let row_done = if scan.is_eof() {
        true
    } else if scan.eat_byte(delim) {
        false
    } else if scan.eat_newline() {
        true
    } else {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            scan.pos,
            "unexpected byte after quoted CSV cell",
        ));
    };
    Ok((field, cell_off, row_done))
}

fn read_csv<'a, S: ValueSink<'a>>(w: &mut ReadWire<'_, 'a, S>, opts: ParseOptions) -> Result<()> {
    let _ = w.scan.strip_utf8_bom();
    let root_off = w.scan.pos;
    if !opts.has_header {
        w.sink.begin_seq(None, root_off)?;
        while !w.scan.is_eof() {
            w.sink.begin_seq(None, w.scan.pos)?;
            loop {
                let (field, cell_off, row_done) = scan_cell(&mut w.scan, opts.delimiter)?;
                w.emit_doubled_quoted_str(field, cell_off)?;
                if row_done {
                    break;
                }
                if w.scan.is_eof() {
                    w.sink.str_wire(WireSpan::new(&[], w.scan.pos as u32))?;
                    break;
                }
            }
            w.sink.end_seq(w.scan.pos)?;
        }
        return w.sink.end_seq(w.scan.pos);
    }

    let mut headers = HeaderCols::new();
    if !w.scan.is_eof() {
        loop {
            let (field, _, row_done) = scan_cell(&mut w.scan, opts.delimiter)?;
            headers.push(field);
            if row_done {
                break;
            }
            if w.scan.is_eof() {
                headers.push(DoubledQuoted::Clean(WireSpan::new(&[], w.scan.pos as u32)));
                break;
            }
        }
    }

    let header_cols = headers.count();
    w.sink.begin_seq(None, root_off)?;
    while !w.scan.is_eof() {
        w.sink
            .begin_map(Some(header_cols), KeyOrder::Source, w.scan.pos)?;
        let mut col = 0_usize;
        loop {
            let (field, cell_off, row_done) = scan_cell(&mut w.scan, opts.delimiter)?;
            if col >= header_cols {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    cell_off,
                    "CSV data row has more columns than header",
                ));
            }
            w.emit_doubled_quoted_key(headers.get(col), cell_off)?;
            w.emit_doubled_quoted_str(field, cell_off)?;
            col += 1;
            if row_done {
                break;
            }
            if w.scan.is_eof() {
                let eof_pos = w.scan.pos;
                if col >= header_cols {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        eof_pos,
                        "CSV data row trailing delimiter exceeds header column count",
                    ));
                }
                w.emit_doubled_quoted_key(headers.get(col), eof_pos)?;
                w.sink.str_wire(WireSpan::new(&[], eof_pos as u32))?;
                break;
            }
        }
        w.sink.end_map(w.scan.pos)?;
    }
    w.sink.end_seq(w.scan.pos)
}

#[inline]
fn emit_cell(em: &mut EmitText<'_>, s: &str, delim: u8) {
    if EmitText::contains_any_4(s, delim, 0x22, b'\r', b'\n') {
        em.push_doubled_quoted(s, 0x22);
    } else {
        em.push_str(s);
    }
}

fn emit_csv_doc(doc: &Document<'_>, delimiter: u8, out: &mut String) -> Result<()> {
    check_delimiter(delimiter)?;
    let Some(root) = doc.root() else {
        return Ok(());
    };
    if !root.is_array() {
        return Ok(());
    }
    let Some(first_row) = root.at(0) else {
        return Ok(());
    };
    let mut em = EmitText::new(out);
    if first_row.is_object() {
        let headers: Vec<&str> = first_row.children().map(|ch| ch.key()).collect();
        let mut header_occ = Vec::with_capacity(headers.len());
        for (i, &h) in headers.iter().enumerate() {
            let occ = headers[..i].iter().filter(|&&prev| prev == h).count();
            header_occ.push(occ);
        }
        for (i, &h) in headers.iter().enumerate() {
            if i > 0 {
                em.push_ascii(delimiter);
            }
            emit_cell(&mut em, h, delimiter);
        }
        em.push_ascii(b'\n');
        for row in root.children() {
            for (i, &h) in headers.iter().enumerate() {
                if i > 0 {
                    em.push_ascii(delimiter);
                }
                let val = row
                    .children()
                    .filter(|ch| ch.key() == h)
                    .nth(header_occ[i])
                    .map_or("", |n| n.text());
                emit_cell(&mut em, val, delimiter);
            }
            em.push_ascii(b'\n');
        }
    } else if first_row.is_array() {
        for row in root.children() {
            for (i, cell) in row.children().enumerate() {
                if i > 0 {
                    em.push_ascii(delimiter);
                }
                emit_cell(&mut em, cell.text(), delimiter);
            }
            em.push_ascii(b'\n');
        }
    }
    Ok(())
}

/// Validates that `delimiter` is a supported single-byte ASCII tabular delimiter.
#[inline]
pub const fn check_delimiter(delimiter: u8) -> Result<()> {
    if delimiter < 0x80 && !matches!(delimiter, 0x22 | b'\r' | b'\n') {
        Ok(())
    } else {
        Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "CSV delimiter must be an ASCII byte other than '\"', '\\r', or '\\n'",
        ))
    }
}

/// Validates RFC 4180 CSV with default comma delimiter and header row.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_with(raw, ParseOptions::default())
}

/// Validates RFC 4180 CSV with custom [`ParseOptions`].
#[inline]
pub fn validate_with(raw: &[u8], opts: ParseOptions) -> Result<()> {
    check_delimiter(opts.delimiter)?;
    validate_wire(raw, DEFAULT_MAX_DEPTH, |w| read_csv(w, opts))
}

/// Parses RFC 4180 CSV into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8], opts: ParseOptions) -> Result<()> {
    check_delimiter(opts.delimiter)?;
    parse_wire_into(doc, raw, Format::Csv, DEFAULT_MAX_DEPTH, |w| {
        read_csv(w, opts)
    })
}

/// Parses RFC 4180 CSV with default options into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    parse_with(raw, ParseOptions::default())
}

/// Parses RFC 4180 CSV with custom [`ParseOptions`] into a new zero-copy [`Document`].
#[inline]
pub fn parse_with(raw: &[u8], opts: ParseOptions) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw, opts)?;
    Ok(doc)
}

/// Serializes a tabular [`Document`] into RFC 4180 CSV using `,` as delimiter.
pub fn write_string(doc: &Document<'_>) -> String {
    let mut out = String::with_capacity(doc.raw_input().len() + 32);
    emit_csv_doc(doc, b',', &mut out).expect("',' is a valid ASCII CSV delimiter");
    out
}

/// Serializes a tabular [`Document`] into delimited text using a validated ASCII `delimiter`.
pub fn write_string_with(doc: &Document<'_>, delimiter: u8) -> Result<String> {
    let mut out = String::with_capacity(doc.raw_input().len() + 32);
    emit_csv_doc(doc, delimiter, &mut out)?;
    Ok(out)
}
