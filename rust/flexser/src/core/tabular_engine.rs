// SPDX-License-Identifier: MIT

//! RFC 4180 tabular row/cell engine synchronized with C++ `core/tabular_engine.hpp`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::ValueSink;

/// Options for [`parse_tabular`].
#[derive(Clone, Copy, Debug)]
pub struct TabularOptions {
    /// Column separator byte (default `b','`).
    pub delimiter: u8,
    /// Interpret first row as object header keys (`true`) or emit array of row arrays (`false`).
    pub has_header: bool,
}

impl Default for TabularOptions {
    fn default() -> Self {
        Self {
            delimiter: b',',
            has_header: true,
        }
    }
}

/// Parses an RFC 4180 CSV/TSV stream into `sink`.
pub fn parse_tabular(input: &[u8], opts: TabularOptions, sink: &mut impl ValueSink) -> Result<()> {
    let bytes = if input.starts_with(b"\xEF\xBB\xBF") {
        &input[3..]
    } else {
        input
    };
    let rows = scan_csv_rows(bytes, opts.delimiter)?;
    let root = sink.begin_array()?;
    if rows.is_empty() {
        return sink.end_array(root, 0);
    }
    if opts.has_header {
        let headers = &rows[0];
        let mut count = 0u32;
        for row in &rows[1..] {
            let obj = sink.begin_object()?;
            let mut pairs = 0u32;
            for (idx, h) in headers.iter().enumerate() {
                sink.on_key(h)?;
                if let Some(cell) = row.get(idx) {
                    emit_csv_cell(cell, sink)?;
                } else {
                    sink.on_null()?;
                }
                pairs += 1;
            }
            sink.end_object(obj, pairs)?;
            count += 1;
        }
        sink.end_array(root, count)
    } else {
        for row in &rows {
            let arr = sink.begin_array()?;
            for cell in row {
                emit_csv_cell(cell, sink)?;
            }
            sink.end_array(arr, row.len() as u32)?;
        }
        sink.end_array(root, rows.len() as u32)
    }
}

fn emit_csv_cell(cell: &str, sink: &mut impl ValueSink) -> Result<()> {
    if let Ok(iv) = cell.parse::<i64>() {
        return sink.on_i64(iv);
    }
    if let Ok(fv) = cell.parse::<f64>()
        && fv.is_finite()
    {
        return sink.on_f64(fv);
    }
    sink.on_str(cell)
}

fn scan_csv_rows(bytes: &[u8], delim: u8) -> Result<Vec<Vec<String>>> {
    let mut rows = Vec::new();
    let mut pos = 0usize;
    while pos < bytes.len() {
        if matches!(bytes[pos], b'\r' | b'\n') {
            pos += 1;
            continue;
        }
        let mut row = Vec::new();
        loop {
            if pos < bytes.len() && bytes[pos] == b'"' {
                let open = pos;
                pos += 1;
                let mut cell = Vec::new();
                let mut closed = false;
                while pos < bytes.len() {
                    if bytes[pos] == b'"' {
                        if bytes.get(pos + 1) == Some(&b'"') {
                            cell.push(b'"');
                            pos += 2;
                        } else {
                            pos += 1;
                            closed = true;
                            break;
                        }
                    } else {
                        cell.push(bytes[pos]);
                        pos += 1;
                    }
                }
                if !closed {
                    return Err(Error::new(ErrorCode::UnexpectedEof, open));
                }
                row.push(
                    String::from_utf8(cell)
                        .map_err(|_| Error::new(ErrorCode::InvalidUtf8, open))?,
                );
            } else {
                let start = pos;
                while pos < bytes.len()
                    && bytes[pos] != delim
                    && !matches!(bytes[pos], b'\r' | b'\n')
                {
                    if bytes[pos] == b'"' {
                        return Err(Error::new(ErrorCode::InvalidSyntax, pos));
                    }
                    pos += 1;
                }
                let s = std::str::from_utf8(&bytes[start..pos])
                    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, start))?;
                row.push(s.to_owned());
            }
            if pos < bytes.len() && bytes[pos] == delim {
                pos += 1;
            } else {
                if bytes.get(pos) == Some(&b'\r') {
                    pos += 1;
                }
                if bytes.get(pos) == Some(&b'\n') {
                    pos += 1;
                }
                break;
            }
        }
        rows.push(row);
    }
    Ok(rows)
}
