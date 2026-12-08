// SPDX-License-Identifier: MIT

//! Zero-allocation SIMD-framed Newline-Delimited JSON (`NDJSON`) streaming engine.

use crate::core::error::{Error, Result};
use crate::core::json_cursor::{JsonCursor, default_level};
use crate::core::simd_scan::{find_newline, skip_ws};

/// Streams non-empty NDJSON records in `input` with `0` per-line heap allocations.
pub fn for_each_ndjson_line<'de>(
    input: &'de [u8],
    scratch: &mut Vec<u8>,
    mut on_record: impl FnMut(usize, &mut JsonCursor<'de, '_>) -> Result<()>,
) -> Result<usize> {
    let level = default_level();
    let mut offset = 0usize;
    let mut line_no = 0usize;
    let mut records = 0usize;

    while offset < input.len() {
        let rem = &input[offset..];
        let (line, next_offset) = match find_newline(level, rem) {
            Some(rel_nl) => (&rem[..rel_nl], offset + rel_nl + 1),
            None => (rem, input.len()),
        };
        let ws_end = skip_ws(line, 0);
        if ws_end < line.len() {
            let mut cur = JsonCursor::with_level(line, scratch, level);
            on_record(line_no, &mut cur).map_err(|e| Error::new(e.code, offset + e.offset))?;
            cur.finish()
                .map_err(|e| Error::new(e.code, offset + e.offset))?;
            records += 1;
        }
        offset = next_offset;
        line_no += 1;
    }
    Ok(records)
}

/// Splits `input` at exact `\n` NDJSON boundaries into at most `max_chunks` non-empty windows.
pub fn split_ndjson_chunks(input: &[u8], max_chunks: usize) -> Vec<&[u8]> {
    if input.is_empty() {
        return Vec::new();
    }
    let chunks = max_chunks.max(1);
    if chunks == 1 || input.len() < 4096 {
        return if skip_ws(input, 0) < input.len() {
            vec![input]
        } else {
            Vec::new()
        };
    }
    let level = default_level();
    let target_stride = input.len().div_ceil(chunks).max(1);
    let mut out = Vec::with_capacity(chunks);
    let mut start = 0usize;

    for idx in 1..chunks {
        if start >= input.len() {
            break;
        }
        let approx = (idx * target_stride).max(start);
        if approx >= input.len() {
            break;
        }
        match find_newline(level, &input[approx..]) {
            Some(rel_nl) => {
                let end = approx + rel_nl + 1;
                let window = &input[start..end];
                if skip_ws(window, 0) < window.len() {
                    out.push(window);
                }
                start = end;
            }
            None => break,
        }
    }
    if start < input.len() {
        let tail = &input[start..];
        if skip_ws(tail, 0) < tail.len() {
            out.push(tail);
        }
    }
    out
}
