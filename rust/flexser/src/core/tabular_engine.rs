// SPDX-License-Identifier: MIT

//! Shared single-pass RFC 4180 tabular engine (`CSV` / custom ASCII-delimiter tables) with
//! zero-allocation validation and zero-copy borrowed cells over the 16-byte [`Document`] tape.

use fearless_simd::Level;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::simd_scan::{find_byte, strip_utf8_bom, validate_utf8_at};
use crate::core::tape::{Document, Format, NodeKind, RawSpan, TapeNode};

/// Configurable ASCII delimiter and header semantics for RFC 4180 tabular parsing.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TabularParseOptions {
    /// Single-byte ASCII field delimiter other than `'"'`, `'\r'`, or `'\n'` (default `b','`).
    pub delimiter: u8,
    /// Interpret the first row as object field names (`true`) or parse as array-of-arrays (`false`).
    pub has_header: bool,
}

impl Default for TabularParseOptions {
    #[inline]
    fn default() -> Self {
        Self {
            delimiter: b',',
            has_header: true,
        }
    }
}

/// Validates that `delimiter` is a single-byte ASCII character distinct from quote and line breaks.
#[inline]
pub const fn check_tabular_delimiter(delimiter: u8) -> Result<()> {
    if delimiter < 0x80 && !matches!(delimiter, b'"' | b'\r' | b'\n') {
        Ok(())
    } else {
        Err(Error::new(
            ErrorCode::InvalidSyntax,
            0,
            "CSV delimiter must be an ASCII byte other than '\"', '\\r', or '\\n'",
        ))
    }
}

#[inline]
fn finish_cell_tail(raw: &[u8], mut p: usize, delim: u8) -> Result<(usize, bool)> {
    let end = raw.len();
    if p >= end {
        return Ok((p, true));
    }
    let b = raw[p];
    if b == delim {
        return Ok((p + 1, false));
    }
    if b == b'\r' {
        p += 1;
        if p < end && raw[p] == b'\n' {
            p += 1;
        }
        return Ok((p, true));
    }
    if b == b'\n' {
        return Ok((p + 1, true));
    }
    Err(Error::new(
        ErrorCode::InvalidSyntax,
        p,
        "unexpected byte after quoted CSV cell",
    ))
}

fn scan_csv_cell(
    level: Level,
    raw: &[u8],
    pos: usize,
    delim: u8,
    mut arena: Option<&mut Vec<u8>>,
) -> Result<(RawSpan, usize, bool)> {
    let end = raw.len();
    if pos < end && raw[pos] == b'"' {
        let s0 = pos + 1;
        let Some(qrel) = find_byte(level, &raw[s0..end], b'"') else {
            let _ = validate_utf8_at(&raw[s0..end], s0)?;
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                pos,
                "unclosed quoted CSV cell",
            ));
        };
        let mut p = s0 + qrel;
        let _ = validate_utf8_at(&raw[s0..p], s0)?;
        if p + 1 >= end || raw[p + 1] != b'"' {
            let span = RawSpan {
                off: s0 as u32,
                len: (p - s0) as u32,
                in_arena: false,
            };
            let (next_p, row_done) = finish_cell_tail(raw, p + 1, delim)?;
            return Ok((span, next_p, row_done));
        }

        let arena_off = if let Some(buf) = arena.as_deref_mut() {
            let off = buf.len() as u32;
            buf.extend_from_slice(&raw[s0..p]);
            off
        } else {
            0
        };
        loop {
            if p >= end {
                return Err(Error::new(
                    ErrorCode::UnclosedQuote,
                    pos,
                    "unclosed escaped quote in CSV cell",
                ));
            }
            if raw[p] == b'"' {
                if p + 1 < end && raw[p + 1] == b'"' {
                    if let Some(buf) = arena.as_deref_mut() {
                        buf.push(b'"');
                    }
                    p += 2;
                    continue;
                }
                p += 1;
                break;
            }
            let seg = p;
            while p < end && raw[p] != b'"' {
                p += 1;
            }
            let _ = validate_utf8_at(&raw[seg..p], seg)?;
            if let Some(buf) = arena.as_deref_mut() {
                buf.extend_from_slice(&raw[seg..p]);
            }
        }
        let arena_len = arena.map_or(0u32, |buf| (buf.len() as u32) - arena_off);
        let (next_p, row_done) = finish_cell_tail(raw, p, delim)?;
        return Ok((
            RawSpan {
                off: arena_off,
                len: arena_len,
                in_arena: true,
            },
            next_p,
            row_done,
        ));
    }

    let mut p = pos;
    while p < end {
        let b = raw[p];
        if b == delim || b == b'\n' || b == b'\r' {
            break;
        }
        if b == b'"' {
            let _ = validate_utf8_at(&raw[pos..p], pos)?;
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                p,
                "unescaped quote inside bare CSV cell",
            ));
        }
        p += 1;
    }
    let _ = validate_utf8_at(&raw[pos..p], pos)?;
    let span = RawSpan {
        off: pos as u32,
        len: (p - pos) as u32,
        in_arena: false,
    };
    let (next_p, row_done) = finish_cell_tail(raw, p, delim)?;
    Ok((span, next_p, row_done))
}

fn run_csv<'a>(
    raw: &'a [u8],
    mut doc: Option<&mut Document<'a>>,
    opts: TabularParseOptions,
) -> Result<()> {
    check_tabular_delimiter(opts.delimiter)?;
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);

    if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Csv, (raw.len() / 4) + 16);
    }
    let level = Level::new();
    let end = raw.len();
    let mut pos = bom;

    if !opts.has_header {
        let root_idx = doc.as_deref_mut().map_or(0, |d| {
            d.push_container(
                NodeKind::Array,
                TapeNode::NULL_IDX,
                RawSpan::default(),
                false,
                0,
                false,
            )
        });
        while pos < end {
            let row_idx = doc.as_deref_mut().map_or(0, |d| {
                d.push_container(
                    NodeKind::Array,
                    root_idx,
                    RawSpan::default(),
                    false,
                    0,
                    false,
                )
            });
            let mut row_done = false;
            while !row_done {
                let (cspan, next_p, done) = scan_csv_cell(
                    level,
                    raw,
                    pos,
                    opts.delimiter,
                    doc.as_deref_mut().map(Document::arena_mut),
                )?;
                pos = next_p;
                row_done = done;
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(NodeKind::String, row_idx, RawSpan::default(), cspan, false);
                }
                if !row_done && pos == end {
                    if let Some(d) = doc.as_deref_mut() {
                        d.push_leaf(
                            NodeKind::String,
                            row_idx,
                            RawSpan::default(),
                            RawSpan {
                                off: end as u32,
                                len: 0,
                                in_arena: false,
                            },
                            false,
                        );
                    }
                    break;
                }
            }
            if let Some(d) = doc.as_deref_mut() {
                d.close_container(row_idx);
            }
        }
        if let Some(d) = doc {
            d.close_container(root_idx);
        }
        return Ok(());
    }

    let build_dom = doc.is_some();
    let mut headers: Vec<RawSpan> = Vec::new();
    let mut header_cols = 0usize;
    if pos < end {
        let mut row_done = false;
        while !row_done {
            let (hspan, next_p, done) = scan_csv_cell(
                level,
                raw,
                pos,
                opts.delimiter,
                doc.as_deref_mut().map(Document::arena_mut),
            )?;
            pos = next_p;
            row_done = done;
            header_cols += 1;
            if build_dom {
                headers.push(hspan);
            }
            if !row_done && pos == end {
                header_cols += 1;
                if build_dom {
                    headers.push(RawSpan {
                        off: end as u32,
                        len: 0,
                        in_arena: false,
                    });
                }
                break;
            }
        }
    }

    let root_idx = doc.as_deref_mut().map_or(0, |d| {
        d.push_container(
            NodeKind::Array,
            TapeNode::NULL_IDX,
            RawSpan::default(),
            false,
            0,
            false,
        )
    });

    while pos < end {
        let obj_idx = doc.as_deref_mut().map_or(0, |d| {
            d.push_container(
                NodeKind::Object,
                root_idx,
                RawSpan::default(),
                false,
                0,
                false,
            )
        });
        let mut col = 0usize;
        let mut row_done = false;
        while !row_done {
            let cell_off = pos;
            let (cspan, next_p, done) = scan_csv_cell(
                level,
                raw,
                pos,
                opts.delimiter,
                doc.as_deref_mut().map(Document::arena_mut),
            )?;
            pos = next_p;
            row_done = done;
            if col >= header_cols {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    cell_off,
                    "CSV data row has more columns than header",
                ));
            }
            if let Some(d) = doc.as_deref_mut() {
                d.push_leaf(NodeKind::String, obj_idx, headers[col], cspan, false);
            }
            col += 1;
            if !row_done && pos == end {
                if col >= header_cols {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        end,
                        "CSV data row trailing delimiter exceeds header column count",
                    ));
                }
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::String,
                        obj_idx,
                        headers[col],
                        RawSpan {
                            off: end as u32,
                            len: 0,
                            in_arena: false,
                        },
                        false,
                    );
                }
                break;
            }
        }
        if let Some(d) = doc.as_deref_mut() {
            d.close_container(obj_idx);
        }
    }

    if let Some(d) = doc {
        d.close_container(root_idx);
    }
    Ok(())
}

/// Validates RFC 4180 CSV syntax and UTF-8 in a single pass with zero heap allocations.
pub fn validate_csv(raw: &[u8], opts: TabularParseOptions) -> Result<()> {
    run_csv(raw, None, opts)
}

/// Parses RFC 4180 CSV into `doc` with zero-copy header keys and cell values.
pub fn parse_csv_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: TabularParseOptions,
) -> Result<()> {
    run_csv(raw, Some(doc), opts)
}

fn push_csv_cell(s: &str, delim: char, out: &mut String) {
    let needs_quote = s
        .chars()
        .any(|c| c == delim || c == '"' || c == '\n' || c == '\r');
    if !needs_quote {
        out.push_str(s);
        return;
    }
    out.push('"');
    for ch in s.chars() {
        if ch == '"' {
            out.push_str("\"\"");
        } else {
            out.push(ch);
        }
    }
    out.push('"');
}

/// Serializes a tabular [`Document`] (`Array` of `Object`s or `Array` of `Array`s) to delimited text.
pub fn write_doc_csv(doc: &Document<'_>, delimiter: u8, out: &mut String) -> Result<()> {
    check_tabular_delimiter(delimiter)?;
    let Some(root) = doc.root() else {
        return Ok(());
    };
    if !root.is_array() {
        return Ok(());
    }
    let delim = delimiter as char;
    let Some(first_row) = root.at(0) else {
        return Ok(());
    };
    if first_row.is_object() {
        let headers: Vec<&str> = first_row.children().map(|ch| ch.key()).collect();
        let mut header_occ = Vec::with_capacity(headers.len());
        for (i, &h) in headers.iter().enumerate() {
            let occ = headers[..i].iter().filter(|&&prev| prev == h).count();
            header_occ.push(occ);
        }
        for (i, &h) in headers.iter().enumerate() {
            if i > 0 {
                out.push(delim);
            }
            push_csv_cell(h, delim, out);
        }
        out.push('\n');
        for row in root.children() {
            for (i, &h) in headers.iter().enumerate() {
                if i > 0 {
                    out.push(delim);
                }
                let val = row
                    .children()
                    .filter(|ch| ch.key() == h)
                    .nth(header_occ[i])
                    .map_or("", |n| n.text());
                push_csv_cell(val, delim, out);
            }
            out.push('\n');
        }
    } else if first_row.is_array() {
        for row in root.children() {
            for (i, cell) in row.children().enumerate() {
                if i > 0 {
                    out.push(delim);
                }
                push_csv_cell(cell.text(), delim, out);
            }
            out.push('\n');
        }
    }
    Ok(())
}
