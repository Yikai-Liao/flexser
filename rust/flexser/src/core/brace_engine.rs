// SPDX-License-Identifier: MIT

//! Shared iterative explicit-stack RFC 8259 JSON and NDJSON engine parameterized over
//! zero-DOM validation and zero-copy 16-byte [`Document`] tape construction.

use fearless_simd::Level;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::simd_scan::{
    find_byte, find_quoted_stop, skip_json_ws, strip_utf8_bom, validate_utf8_at,
};
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode};

/// Configurable structural limits for brace-delimited text parsers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BraceParseOptions {
    /// Maximum nested container depth (`Object` / `Array`).
    pub max_depth: usize,
}

impl Default for BraceParseOptions {
    #[inline]
    fn default() -> Self {
        Self { max_depth: 512 }
    }
}

trait BraceSink {
    fn needs_unescape_buf(&self) -> bool;
    fn unescape_scratch(&mut self) -> Option<&mut Vec<u8>>;
    fn open_container(&mut self, kind: NodeKind, parent: u32, key: RawSpan) -> u32;
    fn close_container(&mut self, idx: u32);
    fn emit_leaf(
        &mut self,
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        val: RawSpan,
        bool_val: bool,
    );
}

struct ValidateBraceSink;

impl BraceSink for ValidateBraceSink {
    #[inline(always)]
    fn needs_unescape_buf(&self) -> bool {
        false
    }

    #[inline(always)]
    fn unescape_scratch(&mut self) -> Option<&mut Vec<u8>> {
        None
    }

    #[inline(always)]
    fn open_container(&mut self, _kind: NodeKind, _parent: u32, _key: RawSpan) -> u32 {
        0
    }

    #[inline(always)]
    fn close_container(&mut self, _idx: u32) {}

    #[inline(always)]
    fn emit_leaf(
        &mut self,
        _kind: NodeKind,
        _parent: u32,
        _key: RawSpan,
        _val: RawSpan,
        _bool_val: bool,
    ) {
    }
}

struct TapeBraceSink<'doc, 'a> {
    doc: &'doc mut Document<'a>,
}

impl BraceSink for TapeBraceSink<'_, '_> {
    #[inline(always)]
    fn needs_unescape_buf(&self) -> bool {
        true
    }

    #[inline(always)]
    fn unescape_scratch(&mut self) -> Option<&mut Vec<u8>> {
        Some(self.doc.arena_mut())
    }

    #[inline(always)]
    fn open_container(&mut self, kind: NodeKind, parent: u32, key: RawSpan) -> u32 {
        self.doc.push_container(kind, parent, key, false, 0, false)
    }

    #[inline(always)]
    fn close_container(&mut self, idx: u32) {
        self.doc.close_container(idx);
    }

    #[inline(always)]
    fn emit_leaf(
        &mut self,
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        val: RawSpan,
        bool_val: bool,
    ) {
        self.doc.push_leaf(kind, parent, key, val, bool_val);
    }
}

#[derive(Clone, Copy)]
enum StackFrame {
    Object { node_idx: u32 },
    Array { node_idx: u32 },
}

#[inline(always)]
fn decode_hex4(bytes: &[u8], err_off: usize) -> Result<u16> {
    if bytes.len() < 4 {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            err_off,
            "truncated \\uXXXX hex escape",
        ));
    }
    let mut acc = 0u16;
    for (i, &b) in bytes[..4].iter().enumerate() {
        let nib = match b {
            b'0'..=b'9' => b - b'0',
            b'a'..=b'f' => b - b'a' + 10,
            b'A'..=b'F' => b - b'A' + 10,
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    err_off + i,
                    "invalid hex digit in \\uXXXX escape",
                ));
            }
        };
        acc = (acc << 4) | (nib as u16);
    }
    Ok(acc)
}

fn scan_json_string<S: BraceSink>(
    level: Level,
    src: &[u8],
    quote_pos: usize,
    base_off: usize,
    sink: &mut S,
) -> Result<(RawSpan, usize)> {
    let start = quote_pos + 1;
    let stop_rel = find_quoted_stop(level, &src[start..], b'"');
    let hit = start + stop_rel;
    if hit >= src.len() {
        let _ = validate_utf8_at(&src[start..], base_off + start)?;
        return Err(Error::new(
            ErrorCode::UnclosedQuote,
            base_off + quote_pos,
            "unclosed JSON string literal",
        ));
    }
    let b = src[hit];
    if b == b'"' {
        let _ = validate_utf8_at(&src[start..hit], base_off + start)?;
        return Ok((
            RawSpan {
                off: (base_off + start) as u32,
                len: (hit - start) as u32,
                in_arena: false,
            },
            hit + 1,
        ));
    }
    if b < 0x20 {
        let _ = validate_utf8_at(&src[start..hit], base_off + start)?;
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + hit,
            "unescaped control character in JSON string",
        ));
    }

    let _ = validate_utf8_at(&src[start..hit], base_off + start)?;
    let arena_start = if sink.needs_unescape_buf() {
        let arena = sink.unescape_scratch().expect("arena available");
        let off = arena.len() as u32;
        arena.extend_from_slice(&src[start..hit]);
        off
    } else {
        0
    };

    let mut cur = hit;
    loop {
        if cur >= src.len() {
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                base_off + quote_pos,
                "unclosed JSON string literal",
            ));
        }
        debug_assert_eq!(src[cur], b'\\');
        let esc_pos = cur;
        cur += 1;
        if cur >= src.len() {
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                base_off + esc_pos,
                "unterminated escape at end of JSON string",
            ));
        }
        let esc = src[cur];
        cur += 1;
        let mut utf8_buf = [0u8; 4];
        let decoded: &[u8] = match esc {
            b'"' => b"\"",
            b'\\' => b"\\",
            b'/' => b"/",
            b'b' => b"\x08",
            b'f' => b"\x0C",
            b'n' => b"\n",
            b'r' => b"\r",
            b't' => b"\t",
            b'u' => {
                let u1 = decode_hex4(&src[cur..], base_off + cur)?;
                cur += 4;
                let cp: u32 = if (0xD800..=0xDBFF).contains(&u1) {
                    if cur + 6 > src.len() || src[cur] != b'\\' || src[cur + 1] != b'u' {
                        return Err(Error::new(
                            ErrorCode::InvalidEscape,
                            base_off + esc_pos,
                            "unpaired high UTF-16 surrogate in JSON string",
                        ));
                    }
                    let u2 = decode_hex4(&src[cur + 2..], base_off + cur + 2)?;
                    if !(0xDC00..=0xDFFF).contains(&u2) {
                        return Err(Error::new(
                            ErrorCode::InvalidEscape,
                            base_off + cur,
                            "invalid low UTF-16 surrogate in JSON string",
                        ));
                    }
                    cur += 6;
                    0x1_0000 + (((u1 as u32 - 0xD800) << 10) | (u2 as u32 - 0xDC00))
                } else if (0xDC00..=0xDFFF).contains(&u1) {
                    return Err(Error::new(
                        ErrorCode::InvalidEscape,
                        base_off + esc_pos,
                        "lone low UTF-16 surrogate in JSON string",
                    ));
                } else {
                    u1 as u32
                };
                let ch = char::from_u32(cp).ok_or_else(|| {
                    Error::new(
                        ErrorCode::InvalidEscape,
                        base_off + esc_pos,
                        "invalid Unicode scalar value",
                    )
                })?;
                ch.encode_utf8(&mut utf8_buf).as_bytes()
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    base_off + esc_pos,
                    "unknown escape sequence in JSON string",
                ));
            }
        };
        if let Some(arena) = sink.unescape_scratch() {
            arena.extend_from_slice(decoded);
        }

        let seg_start = cur;
        let rel = find_quoted_stop(level, &src[seg_start..], b'"');
        let next_hit = seg_start + rel;
        if next_hit >= src.len() {
            let _ = validate_utf8_at(&src[seg_start..], base_off + seg_start)?;
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                base_off + quote_pos,
                "unclosed JSON string literal",
            ));
        }
        let _ = validate_utf8_at(&src[seg_start..next_hit], base_off + seg_start)?;
        let nb = src[next_hit];
        if nb < 0x20 {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                base_off + next_hit,
                "unescaped control character in JSON string",
            ));
        }
        if let Some(arena) = sink.unescape_scratch() {
            arena.extend_from_slice(&src[seg_start..next_hit]);
        }
        if nb == b'"' {
            let arena_len = sink
                .unescape_scratch()
                .map_or(0u32, |a| (a.len() as u32) - arena_start);
            return Ok((
                RawSpan {
                    off: arena_start,
                    len: arena_len,
                    in_arena: true,
                },
                next_hit + 1,
            ));
        }
        cur = next_hit;
    }
}

#[inline]
fn scan_json_number(
    src: &[u8],
    start: usize,
    base_off: usize,
) -> Result<(NodeKind, RawSpan, usize)> {
    let mut pos = start;
    if src[pos] == b'-' {
        pos += 1;
        if pos >= src.len() {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + start,
                "incomplete negative sign in JSON number",
            ));
        }
    }
    match src[pos] {
        b'0' => {
            pos += 1;
            if pos < src.len() && src[pos].is_ascii_digit() {
                return Err(Error::new(
                    ErrorCode::InvalidNumber,
                    base_off + start,
                    "leading zero not permitted in RFC 8259 number",
                ));
            }
        }
        b'1'..=b'9' => {
            pos += 1;
            while pos < src.len() && src[pos].is_ascii_digit() {
                pos += 1;
            }
        }
        _ => {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + pos,
                "expected digit in JSON number",
            ));
        }
    }

    let mut is_float = false;
    if pos < src.len() && src[pos] == b'.' {
        is_float = true;
        pos += 1;
        if pos >= src.len() || !src[pos].is_ascii_digit() {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + pos,
                "expected fractional digit after '.' in JSON number",
            ));
        }
        pos += 1;
        while pos < src.len() && src[pos].is_ascii_digit() {
            pos += 1;
        }
    }
    if pos < src.len() && (src[pos] == b'e' || src[pos] == b'E') {
        is_float = true;
        pos += 1;
        if pos < src.len() && (src[pos] == b'+' || src[pos] == b'-') {
            pos += 1;
        }
        if pos >= src.len() || !src[pos].is_ascii_digit() {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                base_off + pos,
                "expected exponent digit in JSON number",
            ));
        }
        pos += 1;
        while pos < src.len() && src[pos].is_ascii_digit() {
            pos += 1;
        }
    }

    let kind = if is_float {
        NodeKind::Float
    } else {
        NodeKind::Int
    };
    Ok((
        kind,
        RawSpan {
            off: (base_off + start) as u32,
            len: (pos - start) as u32,
            in_arena: false,
        },
        pos,
    ))
}

#[inline]
fn parse_object_key<S: BraceSink>(
    level: Level,
    src: &[u8],
    pos: usize,
    base_off: usize,
    sink: &mut S,
) -> Result<(RawSpan, usize)> {
    if pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            base_off + pos,
            "unexpected EOF expecting JSON object key",
        ));
    }
    if src[pos] != b'"' {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + pos,
            "expected double-quoted JSON object key",
        ));
    }
    let (key_span, after_key) = scan_json_string(level, src, pos, base_off, sink)?;
    let colon_pos = skip_json_ws(src, after_key);
    if colon_pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            base_off + colon_pos,
            "unexpected EOF expecting ':' after JSON object key",
        ));
    }
    if src[colon_pos] != b':' {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + colon_pos,
            "expected ':' after JSON object key",
        ));
    }
    let val_pos = skip_json_ws(src, colon_pos + 1);
    Ok((key_span, val_pos))
}

fn parse_json_unit<S: BraceSink>(
    level: Level,
    src: &[u8],
    base_off: usize,
    initial_parent: u32,
    opts: BraceParseOptions,
    sink: &mut S,
    stack: &mut Vec<StackFrame>,
) -> Result<()> {
    stack.clear();
    let mut pos = skip_json_ws(src, 0);
    if pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            base_off + pos,
            "empty JSON input",
        ));
    }

    let mut current_parent = initial_parent;
    let mut pending_key = RawSpan::default();

    'parse_value: loop {
        if pos >= src.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                base_off + pos,
                "unexpected EOF expecting JSON value",
            ));
        }
        match src[pos] {
            b'{' => {
                if stack.len() >= opts.max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        base_off + pos,
                        "JSON object nesting exceeds max_depth",
                    ));
                }
                let obj_idx = sink.open_container(NodeKind::Object, current_parent, pending_key);
                pos = skip_json_ws(src, pos + 1);
                if pos >= src.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        base_off + pos,
                        "unclosed JSON object",
                    ));
                }
                if src[pos] == b'}' {
                    pos += 1;
                    sink.close_container(obj_idx);
                } else {
                    stack.push(StackFrame::Object { node_idx: obj_idx });
                    let (kspan, next_pos) = parse_object_key(level, src, pos, base_off, sink)?;
                    pending_key = kspan;
                    current_parent = obj_idx;
                    pos = next_pos;
                    continue 'parse_value;
                }
            }
            b'[' => {
                if stack.len() >= opts.max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        base_off + pos,
                        "JSON array nesting exceeds max_depth",
                    ));
                }
                let arr_idx = sink.open_container(NodeKind::Array, current_parent, pending_key);
                pos = skip_json_ws(src, pos + 1);
                if pos >= src.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        base_off + pos,
                        "unclosed JSON array",
                    ));
                }
                if src[pos] == b']' {
                    pos += 1;
                    sink.close_container(arr_idx);
                } else {
                    stack.push(StackFrame::Array { node_idx: arr_idx });
                    pending_key = RawSpan::default();
                    current_parent = arr_idx;
                    continue 'parse_value;
                }
            }
            b'"' => {
                let (vspan, next_pos) = scan_json_string(level, src, pos, base_off, sink)?;
                sink.emit_leaf(NodeKind::String, current_parent, pending_key, vspan, false);
                pos = next_pos;
            }
            b't' => {
                if src.len() - pos < 4 || &src[pos..pos + 4] != b"true" {
                    let code = if b"true".starts_with(&src[pos..]) {
                        ErrorCode::UnexpectedEof
                    } else {
                        ErrorCode::InvalidSyntax
                    };
                    return Err(Error::new(code, base_off + pos, "invalid 'true' literal"));
                }
                sink.emit_leaf(
                    NodeKind::Bool,
                    current_parent,
                    pending_key,
                    RawSpan::default(),
                    true,
                );
                pos += 4;
            }
            b'f' => {
                if src.len() - pos < 5 || &src[pos..pos + 5] != b"false" {
                    let code = if b"false".starts_with(&src[pos..]) {
                        ErrorCode::UnexpectedEof
                    } else {
                        ErrorCode::InvalidSyntax
                    };
                    return Err(Error::new(code, base_off + pos, "invalid 'false' literal"));
                }
                sink.emit_leaf(
                    NodeKind::Bool,
                    current_parent,
                    pending_key,
                    RawSpan::default(),
                    false,
                );
                pos += 5;
            }
            b'n' => {
                if src.len() - pos < 4 || &src[pos..pos + 4] != b"null" {
                    let code = if b"null".starts_with(&src[pos..]) {
                        ErrorCode::UnexpectedEof
                    } else {
                        ErrorCode::InvalidSyntax
                    };
                    return Err(Error::new(code, base_off + pos, "invalid 'null' literal"));
                }
                sink.emit_leaf(
                    NodeKind::Null,
                    current_parent,
                    pending_key,
                    RawSpan {
                        off: (base_off + pos) as u32,
                        len: 4,
                        in_arena: false,
                    },
                    false,
                );
                pos += 4;
            }
            b'-' | b'0'..=b'9' => {
                let (nkind, nspan, next_pos) = scan_json_number(src, pos, base_off)?;
                sink.emit_leaf(nkind, current_parent, pending_key, nspan, false);
                pos = next_pos;
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    base_off + pos,
                    "unexpected byte in JSON value",
                ));
            }
        }

        loop {
            let Some(&frame) = stack.last() else {
                pos = skip_json_ws(src, pos);
                if pos != src.len() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        base_off + pos,
                        "trailing data after top-level JSON value",
                    ));
                }
                return Ok(());
            };

            pos = skip_json_ws(src, pos);
            if pos >= src.len() {
                return Err(Error::new(
                    ErrorCode::UnexpectedEof,
                    base_off + pos,
                    "unexpected EOF inside open JSON container",
                ));
            }
            match frame {
                StackFrame::Object { node_idx } => match src[pos] {
                    b'}' => {
                        pos += 1;
                        stack.pop();
                        sink.close_container(node_idx);
                    }
                    b',' => {
                        pos = skip_json_ws(src, pos + 1);
                        let (kspan, next_pos) = parse_object_key(level, src, pos, base_off, sink)?;
                        pending_key = kspan;
                        current_parent = node_idx;
                        pos = next_pos;
                        continue 'parse_value;
                    }
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            base_off + pos,
                            "expected ',' or '}' in JSON object",
                        ));
                    }
                },
                StackFrame::Array { node_idx } => match src[pos] {
                    b']' => {
                        pos += 1;
                        stack.pop();
                        sink.close_container(node_idx);
                    }
                    b',' => {
                        pos = skip_json_ws(src, pos + 1);
                        if pos >= src.len() {
                            return Err(Error::new(
                                ErrorCode::UnexpectedEof,
                                base_off + pos,
                                "unexpected EOF after ',' in JSON array",
                            ));
                        }
                        if src[pos] == b']' {
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                base_off + pos,
                                "trailing comma not allowed in JSON array",
                            ));
                        }
                        pending_key = RawSpan::default();
                        current_parent = node_idx;
                        continue 'parse_value;
                    }
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            base_off + pos,
                            "expected ',' or ']' in JSON array",
                        ));
                    }
                },
            }
        }
    }
}

/// Validates strict RFC 8259 JSON without constructing a DOM tape or unescape arena.
pub fn validate_json(raw: &[u8], opts: BraceParseOptions) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let level = Level::new();
    let mut sink = ValidateBraceSink;
    let mut stack = Vec::with_capacity(32);
    parse_json_unit(
        level,
        raw,
        0,
        TapeNode::NULL_IDX,
        opts,
        &mut sink,
        &mut stack,
    )
}

/// Parses strict RFC 8259 JSON into `doc` using single-node-per-KV 16-byte zero-copy spans.
pub fn parse_json_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: BraceParseOptions,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let est = (raw.len() / 2) + 8;
    doc.reset_for_input(raw, Format::Json, est);
    let level = Level::new();
    let mut sink = TapeBraceSink { doc };
    let mut stack = Vec::with_capacity(32);
    parse_json_unit(
        level,
        raw,
        0,
        TapeNode::NULL_IDX,
        opts,
        &mut sink,
        &mut stack,
    )
}

/// Calls `on_line(line_bytes, abs_byte_offset)` for every non-blank line in an NDJSON stream.
pub fn for_each_ndjson_line<F>(raw: &[u8], mut on_line: F) -> Result<()>
where
    F: FnMut(&[u8], usize) -> Result<()>,
{
    Document::check_input_size(raw.len())?;
    let (sv, bom) = strip_utf8_bom(raw);
    let level = Level::new();
    let mut pos = 0usize;
    while pos < sv.len() {
        let rel_nl = find_byte(level, &sv[pos..], b'\n').unwrap_or(sv.len() - pos);
        let mut line = &sv[pos..pos + rel_nl];
        let line_off = bom + pos;
        pos += if pos + rel_nl < sv.len() {
            rel_nl + 1
        } else {
            rel_nl
        };
        if line.last() == Some(&b'\r') {
            line = &line[..line.len() - 1];
        }
        if skip_json_ws(line, 0) == line.len() {
            continue;
        }
        on_line(line, line_off)?;
    }
    Ok(())
}

/// Validates an NDJSON byte stream without allocating a DOM tape.
pub fn validate_ndjson(raw: &[u8], opts: BraceParseOptions) -> Result<()> {
    let level = Level::new();
    let mut sink = ValidateBraceSink;
    let mut stack = Vec::with_capacity(32);
    for_each_ndjson_line(raw, |line, line_off| {
        parse_json_unit(
            level,
            line,
            line_off,
            TapeNode::NULL_IDX,
            opts,
            &mut sink,
            &mut stack,
        )
    })
}

/// Parses an NDJSON stream into `doc` as a root [`NodeKind::Array`] of zero-copy JSON records.
pub fn parse_ndjson_into<'a>(
    doc: &mut Document<'a>,
    raw: &'a [u8],
    opts: BraceParseOptions,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let est = (raw.len() / 2) + 16;
    doc.reset_for_input(raw, Format::Ndjson, est);
    let root_idx = doc.push_container(
        NodeKind::Array,
        TapeNode::NULL_IDX,
        RawSpan::default(),
        false,
        0,
        false,
    );
    let level = Level::new();
    let mut stack = Vec::with_capacity(32);
    {
        let mut sink = TapeBraceSink { doc };
        for_each_ndjson_line(raw, |line, line_off| {
            parse_json_unit(level, line, line_off, root_idx, opts, &mut sink, &mut stack)
        })?;
    }
    doc.close_container(root_idx);
    Ok(())
}

/// Writes an RFC 8259 escaped JSON string literal (including quotes) into `out`.
pub fn write_escaped_json_str(s: &str, out: &mut String) {
    out.push('"');
    let bytes = s.as_bytes();
    let mut clean_start = 0usize;
    for (i, &b) in bytes.iter().enumerate() {
        let esc: Option<&str> = match b {
            b'"' => Some("\\\""),
            b'\\' => Some("\\\\"),
            b'\x08' => Some("\\b"),
            b'\x0C' => Some("\\f"),
            b'\n' => Some("\\n"),
            b'\r' => Some("\\r"),
            b'\t' => Some("\\t"),
            0x00..=0x1F => None,
            _ => continue,
        };
        if clean_start < i {
            out.push_str(&s[clean_start..i]);
        }
        match esc {
            Some(seq) => out.push_str(seq),
            None => {
                use std::fmt::Write as _;
                let _ = write!(out, "\\u{:04x}", b);
            }
        }
        clean_start = i + 1;
    }
    if clean_start < bytes.len() {
        out.push_str(&s[clean_start..]);
    }
    out.push('"');
}

/// Serializes any [`Node`] subtree to compact RFC 8259 JSON text.
pub fn write_node_json(node: Node<'_, '_>, out: &mut String) {
    match node.kind() {
        NodeKind::Null => out.push_str("null"),
        NodeKind::Bool => out.push_str(if node.as_bool() == Some(true) {
            "true"
        } else {
            "false"
        }),
        NodeKind::Int | NodeKind::Float => out.push_str(node.text()),
        NodeKind::Object => {
            out.push('{');
            for (i, ch) in node.children().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_escaped_json_str(ch.key(), out);
                out.push(':');
                write_node_json(ch, out);
            }
            out.push('}');
        }
        NodeKind::Array => {
            out.push('[');
            for (i, ch) in node.children().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_node_json(ch, out);
            }
            out.push(']');
        }
        NodeKind::Element => {
            out.push('{');
            write_escaped_json_str(node.name(), out);
            out.push_str(":[");
            for (i, ch) in node.children().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_node_json(ch, out);
            }
            out.push_str("]}");
        }
        _ => write_escaped_json_str(node.text(), out),
    }
}

/// Serializes a [`Document`] as Newline-Delimited JSON (`\n` after each record).
pub fn write_doc_ndjson(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    if root.is_array() {
        for item in root.children() {
            write_node_json(item, out);
            out.push('\n');
        }
    } else {
        write_node_json(root, out);
        out.push('\n');
    }
}
