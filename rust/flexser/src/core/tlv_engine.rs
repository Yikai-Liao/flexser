// SPDX-License-Identifier: MIT

//! Shared iterative Length-Prefixed / Tag-Length-Value engine powering canonical BEP-0003
//! Bencode and complete binary MessagePack with zero-copy byte/string slices.

use std::fmt::Write as _;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{DocCursor, ValueCursor, WalkEvent, WalkOrder};
use crate::core::prim::num::format_u64;
use crate::core::prim::pack::{Endian, read_array, read_u16, read_u32, read_u64};
use crate::core::prim::utf8::check_utf8_at;
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode};

/// Maximum default container nesting depth for binary/TLV formats.
pub const DEFAULT_TLV_MAX_DEPTH: usize = 512;

#[derive(Clone, Copy)]
enum BencodeFrame {
    List {
        node_idx: u32,
    },
    Dict {
        node_idx: u32,
        last_key: Option<(usize, usize)>,
    },
}

#[inline]
fn parse_bencode_byte_slice(raw: &[u8], start: usize) -> Result<((usize, usize), usize)> {
    let colon_rel = raw[start..]
        .iter()
        .take(24)
        .position(|&b| b == b':')
        .ok_or_else(|| {
            Error::new(
                ErrorCode::InvalidSyntax,
                start,
                "missing ':' in Bencode byte-string length",
            )
        })?;
    let digits = &raw[start..start + colon_rel];
    if digits.is_empty() || (digits.len() > 1 && digits[0] == b'0') {
        return Err(Error::new(
            ErrorCode::InvalidNumber,
            start,
            "non-canonical Bencode byte-string length prefix",
        ));
    }
    let mut len = 0usize;
    for &b in digits {
        if !b.is_ascii_digit() {
            return Err(Error::new(
                ErrorCode::InvalidNumber,
                start,
                "non-digit in Bencode byte-string length",
            ));
        }
        len = len
            .checked_mul(10)
            .and_then(|v| v.checked_add((b - b'0') as usize))
            .ok_or_else(|| {
                Error::new(
                    ErrorCode::InvalidNumber,
                    start,
                    "overflow in Bencode byte-string length",
                )
            })?;
    }
    let data_start = start + colon_rel + 1;
    let data_end = data_start.checked_add(len).ok_or_else(|| {
        Error::new(
            ErrorCode::UnexpectedEof,
            data_start,
            "Bencode byte-string length overflows input",
        )
    })?;
    if data_end > raw.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            data_start,
            "truncated Bencode byte-string payload",
        ));
    }
    Ok(((data_start, data_end), data_end))
}

fn parse_bencode_dict_key(
    raw: &[u8],
    pos: usize,
    last_key: &mut Option<(usize, usize)>,
) -> Result<(RawSpan, usize)> {
    if pos >= raw.len() || !raw[pos].is_ascii_digit() {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            pos,
            "Bencode dictionary key must be a byte string",
        ));
    }
    let ((ks, ke), next_pos) = parse_bencode_byte_slice(raw, pos)?;
    if let Some((ps, pe)) = *last_key
        && raw[ps..pe] >= raw[ks..ke]
    {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            pos,
            "Bencode dictionary keys must be strictly sorted and unique (BEP-0003)",
        ));
    }
    *last_key = Some((ks, ke));
    Ok((
        RawSpan {
            off: ks as u32,
            len: (ke - ks) as u32,
            in_arena: false,
        },
        next_pos,
    ))
}

fn run_bencode<'a>(
    raw: &'a [u8],
    mut doc: Option<&mut Document<'a>>,
    max_depth: usize,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    if raw.is_empty() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            0,
            "empty Bencode input",
        ));
    }
    if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Bencode, (raw.len() / 3) + 8);
    }

    let mut stack: Vec<BencodeFrame> = Vec::with_capacity(32);
    let mut pos = 0usize;
    let mut current_parent = TapeNode::NULL_IDX;
    let mut pending_key = RawSpan::default();

    'parse_val: loop {
        if pos >= raw.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                pos,
                "unexpected EOF expecting Bencode value",
            ));
        }
        match raw[pos] {
            b'i' => {
                let num_start = pos + 1;
                let end_rel = raw[num_start..]
                    .iter()
                    .take(32)
                    .position(|&b| b == b'e')
                    .ok_or_else(|| {
                        Error::new(
                            ErrorCode::InvalidNumber,
                            pos,
                            "unterminated Bencode integer",
                        )
                    })?;
                let num_end = num_start + end_rel;
                let digits = &raw[num_start..num_end];
                if digits.is_empty()
                    || digits == b"-0"
                    || (digits.len() > 1 && digits[0] == b'0')
                    || (digits.len() > 2 && digits[0] == b'-' && digits[1] == b'0')
                    || digits[0] == b'+'
                {
                    return Err(Error::new(
                        ErrorCode::InvalidNumber,
                        pos,
                        "non-canonical BEP-0003 Bencode integer",
                    ));
                }
                let s = std::str::from_utf8(digits).map_err(|_| {
                    Error::new(
                        ErrorCode::InvalidNumber,
                        pos,
                        "invalid ASCII in Bencode integer",
                    )
                })?;
                let _ = s.parse::<i64>().map_err(|_| {
                    Error::new(
                        ErrorCode::InvalidNumber,
                        pos,
                        "malformed or overflowing 64-bit Bencode integer",
                    )
                })?;
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        RawSpan {
                            off: num_start as u32,
                            len: (num_end - num_start) as u32,
                            in_arena: false,
                        },
                        false,
                    );
                }
                pos = num_end + 1;
            }
            b'0'..=b'9' => {
                let ((ds, de), next_pos) = parse_bencode_byte_slice(raw, pos)?;
                if let Some(d) = doc.as_deref_mut() {
                    let kind = if std::str::from_utf8(&raw[ds..de]).is_ok() {
                        NodeKind::String
                    } else {
                        NodeKind::Bytes
                    };
                    d.push_leaf(
                        kind,
                        current_parent,
                        pending_key,
                        RawSpan {
                            off: ds as u32,
                            len: (de - ds) as u32,
                            in_arena: false,
                        },
                        false,
                    );
                }
                pos = next_pos;
            }
            b'l' => {
                if stack.len() >= max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        pos,
                        "Bencode list nesting exceeds max_depth",
                    ));
                }
                let list_idx = doc.as_deref_mut().map_or(0, |d| {
                    d.push_container(
                        NodeKind::Array,
                        current_parent,
                        pending_key,
                        false,
                        0,
                        false,
                    )
                });
                pos += 1;
                if pos >= raw.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        pos,
                        "unclosed Bencode list",
                    ));
                }
                if raw[pos] == b'e' {
                    pos += 1;
                    if let Some(d) = doc.as_deref_mut() {
                        d.close_container(list_idx);
                    }
                } else {
                    stack.push(BencodeFrame::List { node_idx: list_idx });
                    current_parent = list_idx;
                    pending_key = RawSpan::default();
                    continue 'parse_val;
                }
            }
            b'd' => {
                if stack.len() >= max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        pos,
                        "Bencode dictionary nesting exceeds max_depth",
                    ));
                }
                let dict_idx = doc.as_deref_mut().map_or(0, |d| {
                    d.push_container(
                        NodeKind::Object,
                        current_parent,
                        pending_key,
                        false,
                        0,
                        false,
                    )
                });
                pos += 1;
                if pos >= raw.len() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        pos,
                        "unclosed Bencode dictionary",
                    ));
                }
                if raw[pos] == b'e' {
                    pos += 1;
                    if let Some(d) = doc.as_deref_mut() {
                        d.close_container(dict_idx);
                    }
                } else {
                    let mut last_key = None;
                    let (kspan, next_pos) = parse_bencode_dict_key(raw, pos, &mut last_key)?;
                    stack.push(BencodeFrame::Dict {
                        node_idx: dict_idx,
                        last_key,
                    });
                    current_parent = dict_idx;
                    pending_key = kspan;
                    pos = next_pos;
                    continue 'parse_val;
                }
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    pos,
                    "unexpected tag byte in Bencode stream",
                ));
            }
        }

        loop {
            let Some(top) = stack.last_mut() else {
                if pos != raw.len() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        pos,
                        "trailing bytes after top-level Bencode value",
                    ));
                }
                return Ok(());
            };
            if pos >= raw.len() {
                return Err(Error::new(
                    ErrorCode::UnexpectedEof,
                    pos,
                    "unclosed Bencode container at EOF",
                ));
            }
            match top {
                BencodeFrame::List { node_idx } => {
                    let idx = *node_idx;
                    if raw[pos] == b'e' {
                        pos += 1;
                        stack.pop();
                        if let Some(d) = doc.as_deref_mut() {
                            d.close_container(idx);
                        }
                    } else {
                        current_parent = idx;
                        pending_key = RawSpan::default();
                        continue 'parse_val;
                    }
                }
                BencodeFrame::Dict { node_idx, last_key } => {
                    let idx = *node_idx;
                    if raw[pos] == b'e' {
                        pos += 1;
                        stack.pop();
                        if let Some(d) = doc.as_deref_mut() {
                            d.close_container(idx);
                        }
                    } else {
                        let (kspan, next_pos) = parse_bencode_dict_key(raw, pos, last_key)?;
                        current_parent = idx;
                        pending_key = kspan;
                        pos = next_pos;
                        continue 'parse_val;
                    }
                }
            }
        }
    }
}

/// Validates canonical BEP-0003 Bencode without constructing a DOM tape.
pub fn validate_bencode(raw: &[u8]) -> Result<()> {
    run_bencode(raw, None, DEFAULT_TLV_MAX_DEPTH)
}

/// Parses canonical BEP-0003 Bencode into `doc` with zero-copy string and byte slices.
pub fn parse_bencode_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_bencode(raw, Some(doc), DEFAULT_TLV_MAX_DEPTH)
}

#[inline]
fn write_bencode_len_prefixed(bytes: &[u8], out: &mut Vec<u8>) {
    let mut nbuf = [0_u8; 24];
    out.extend_from_slice(format_u64(bytes.len() as u64, &mut nbuf));
    out.push(b':');
    out.extend_from_slice(bytes);
}

/// Serializes any [`Node`] subtree as canonical BEP-0003 Bencode using [`DocCursor`] (`WalkOrder::LexBytes`).
pub fn write_node_bencode(node: Node<'_, '_>, out: &mut Vec<u8>) {
    let mut cursor = DocCursor::new(node, WalkOrder::LexBytes, true);
    while let Some(ev) = cursor.next_event() {
        match ev {
            WalkEvent::BeginMap { .. } => out.push(b'd'),
            WalkEvent::MapKey { key, .. } => write_bencode_len_prefixed(key.as_bytes(), out),
            WalkEvent::EndMap { .. } => out.push(b'e'),
            WalkEvent::BeginSeq { .. } => out.push(b'l'),
            WalkEvent::SeqItem { .. } | WalkEvent::BeginElem { .. } | WalkEvent::EndElem { .. } => {
            }
            WalkEvent::EndSeq { .. } => out.push(b'e'),
            WalkEvent::Scalar(n) => match n.kind() {
                NodeKind::Int => {
                    out.push(b'i');
                    out.extend_from_slice(n.text().as_bytes());
                    out.push(b'e');
                }
                NodeKind::Bool => {
                    out.extend_from_slice(if n.as_bool() == Some(true) {
                        b"i1e"
                    } else {
                        b"i0e"
                    });
                }
                _ => write_bencode_len_prefixed(n.as_bytes().unwrap_or_default(), out),
            },
        }
    }
}

#[derive(Clone, Copy)]
enum MsgPackFrame {
    Array { node_idx: u32, remaining: usize },
    Map { node_idx: u32, remaining: usize },
}

#[inline]
fn take_bytes<'a>(raw: &'a [u8], pos: &mut usize, n: usize) -> Result<&'a [u8]> {
    let end = pos.checked_add(n).ok_or_else(|| {
        Error::new(
            ErrorCode::UnexpectedEof,
            *pos,
            "MessagePack payload length overflow",
        )
    })?;
    if end > raw.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            *pos,
            "truncated MessagePack payload",
        ));
    }
    let s = &raw[*pos..end];
    *pos = end;
    Ok(s)
}

#[inline]
fn mp_eof(off: usize) -> Error {
    Error::new(
        ErrorCode::UnexpectedEof,
        off,
        "truncated MessagePack payload",
    )
}

fn parse_msgpack_key<'a>(
    raw: &'a [u8],
    pos: &mut usize,
    doc: Option<&mut Document<'a>>,
) -> Result<RawSpan> {
    if *pos >= raw.len() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            *pos,
            "unexpected EOF expecting MessagePack map key",
        ));
    }
    let tag_pos = *pos;
    let tag = raw[tag_pos];
    *pos += 1;
    let str_len: Option<usize> = match tag {
        0xA0..=0xBF => Some((tag & 0x1F) as usize),
        0xD9 => Some(take_bytes(raw, pos, 1)?[0] as usize),
        0xDA => {
            let v = read_u16(raw, *pos, Endian::Big).ok_or_else(|| mp_eof(*pos))?;
            *pos += 2;
            Some(v as usize)
        }
        0xDB => {
            let v = read_u32(raw, *pos, Endian::Big).ok_or_else(|| mp_eof(*pos))?;
            *pos += 4;
            Some(v as usize)
        }
        _ => None,
    };
    if let Some(n) = str_len {
        let start = *pos;
        let bytes = take_bytes(raw, pos, n)?;
        let _ = check_utf8_at(bytes, start)?;
        return Ok(RawSpan {
            off: start as u32,
            len: n as u32,
            in_arena: false,
        });
    }

    let mut scratch = String::new();
    match tag {
        0x00..=0x7F => {
            let _ = write!(scratch, "{}", tag);
        }
        0xE0..=0xFF => {
            let _ = write!(scratch, "{}", tag as i8);
        }
        0xCC => {
            let _ = write!(scratch, "{}", take_bytes(raw, pos, 1)?[0]);
        }
        0xCD => {
            let v = u16::from_be_bytes(take_bytes(raw, pos, 2)?.try_into().unwrap());
            let _ = write!(scratch, "{}", v);
        }
        0xCE => {
            let v = u32::from_be_bytes(take_bytes(raw, pos, 4)?.try_into().unwrap());
            let _ = write!(scratch, "{}", v);
        }
        0xCF => {
            let v = read_u64(raw, *pos, Endian::Big).ok_or_else(|| mp_eof(*pos))?;
            *pos += 8;
            let _ = write!(scratch, "{}", v);
        }
        0xD0 => {
            let _ = write!(scratch, "{}", take_bytes(raw, pos, 1)?[0] as i8);
        }
        0xD1 => {
            let v = i16::from_be_bytes(take_bytes(raw, pos, 2)?.try_into().unwrap());
            let _ = write!(scratch, "{}", v);
        }
        0xD2 => {
            let v = i32::from_be_bytes(take_bytes(raw, pos, 4)?.try_into().unwrap());
            let _ = write!(scratch, "{}", v);
        }
        0xD3 => {
            let v = i64::from_be_bytes(read_array::<8>(raw, *pos).ok_or_else(|| mp_eof(*pos))?);
            *pos += 8;
            let _ = write!(scratch, "{}", v);
        }
        _ => {
            return Err(Error::new(
                ErrorCode::TypeMismatch,
                tag_pos,
                "unsupported non-scalar MessagePack map key",
            ));
        }
    }
    Ok(doc.map_or(RawSpan::default(), |d| d.append_arena(scratch.as_bytes())))
}

fn push_formatted_num(
    doc: Option<&mut Document<'_>>,
    kind: NodeKind,
    parent: u32,
    key: RawSpan,
    text: &str,
) {
    if let Some(d) = doc {
        let span = d.append_arena(text.as_bytes());
        d.push_leaf(kind, parent, key, span, false);
    }
}

fn run_msgpack<'a>(
    raw: &'a [u8],
    mut doc: Option<&mut Document<'a>>,
    max_depth: usize,
) -> Result<()> {
    Document::check_input_size(raw.len())?;
    if raw.is_empty() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            0,
            "empty MessagePack input",
        ));
    }
    if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::MsgPack, (raw.len() / 2) + 8);
    }

    let mut stack: Vec<MsgPackFrame> = Vec::with_capacity(32);
    let mut pos = 0usize;
    let mut current_parent = TapeNode::NULL_IDX;
    let mut pending_key = RawSpan::default();
    let mut num_buf = String::with_capacity(32);

    'parse_val: loop {
        if pos >= raw.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                pos,
                "unexpected EOF expecting MessagePack value",
            ));
        }
        let tag_pos = pos;
        let tag = raw[pos];
        pos += 1;

        match tag {
            0x00..=0x7F => {
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", tag);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xE0..=0xFF => {
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", tag as i8);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xC0 => {
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::Null,
                        current_parent,
                        pending_key,
                        RawSpan::default(),
                        false,
                    );
                }
            }
            0xC1 => {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    tag_pos,
                    "reserved MessagePack tag 0xC1",
                ));
            }
            0xC2 | 0xC3 => {
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::Bool,
                        current_parent,
                        pending_key,
                        RawSpan::default(),
                        tag == 0xC3,
                    );
                }
            }
            0xCC => {
                let v = take_bytes(raw, &mut pos, 1)?[0];
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xCD => {
                let v = u16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xCE => {
                let v = u32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xCF => {
                let v = u64::from_be_bytes(take_bytes(raw, &mut pos, 8)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xD0 => {
                let v = take_bytes(raw, &mut pos, 1)?[0] as i8;
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xD1 => {
                let v = i16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xD2 => {
                let v = i32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xD3 => {
                let v = i64::from_be_bytes(take_bytes(raw, &mut pos, 8)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Int,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xCA => {
                let v = f32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Float,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xCB => {
                let v = f64::from_be_bytes(take_bytes(raw, &mut pos, 8)?.try_into().unwrap());
                if let Some(d) = doc.as_deref_mut() {
                    num_buf.clear();
                    let _ = write!(num_buf, "{}", v);
                    push_formatted_num(
                        Some(d),
                        NodeKind::Float,
                        current_parent,
                        pending_key,
                        &num_buf,
                    );
                }
            }
            0xA0..=0xBF | 0xD9..=0xDB => {
                let n = match tag {
                    0xA0..=0xBF => (tag & 0x1F) as usize,
                    0xD9 => take_bytes(raw, &mut pos, 1)?[0] as usize,
                    0xDA => u16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap())
                        as usize,
                    _ => u32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap())
                        as usize,
                };
                let start = pos;
                let bytes = take_bytes(raw, &mut pos, n)?;
                let _ = check_utf8_at(bytes, start)?;
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::String,
                        current_parent,
                        pending_key,
                        RawSpan {
                            off: start as u32,
                            len: n as u32,
                            in_arena: false,
                        },
                        false,
                    );
                }
            }
            0xC4..=0xC6 => {
                let n = match tag {
                    0xC4 => take_bytes(raw, &mut pos, 1)?[0] as usize,
                    0xC5 => u16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap())
                        as usize,
                    _ => u32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap())
                        as usize,
                };
                let start = pos;
                let _ = take_bytes(raw, &mut pos, n)?;
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::Bytes,
                        current_parent,
                        pending_key,
                        RawSpan {
                            off: start as u32,
                            len: n as u32,
                            in_arena: false,
                        },
                        false,
                    );
                }
            }
            0xD4..=0xD8 | 0xC7..=0xC9 => {
                let n = match tag {
                    0xD4 => 1usize,
                    0xD5 => 2,
                    0xD6 => 4,
                    0xD7 => 8,
                    0xD8 => 16,
                    0xC7 => take_bytes(raw, &mut pos, 1)?[0] as usize,
                    0xC8 => u16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap())
                        as usize,
                    _ => u32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap())
                        as usize,
                };
                let _ext_type = take_bytes(raw, &mut pos, 1)?;
                let start = pos;
                let _ = take_bytes(raw, &mut pos, n)?;
                if let Some(d) = doc.as_deref_mut() {
                    d.push_leaf(
                        NodeKind::Bytes,
                        current_parent,
                        pending_key,
                        RawSpan {
                            off: start as u32,
                            len: n as u32,
                            in_arena: false,
                        },
                        false,
                    );
                }
            }
            0x90..=0x9F | 0xDC | 0xDD => {
                let count = match tag {
                    0x90..=0x9F => (tag & 0x0F) as usize,
                    0xDC => u16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap())
                        as usize,
                    _ => u32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap())
                        as usize,
                };
                if count > raw.len() - pos {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        tag_pos,
                        "MessagePack array count exceeds remaining input bytes",
                    ));
                }
                if stack.len() >= max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        tag_pos,
                        "MessagePack array nesting exceeds max_depth",
                    ));
                }
                let arr_idx = doc.as_deref_mut().map_or(0, |d| {
                    d.push_container(
                        NodeKind::Array,
                        current_parent,
                        pending_key,
                        false,
                        0,
                        false,
                    )
                });
                if count == 0 {
                    if let Some(d) = doc.as_deref_mut() {
                        d.close_container(arr_idx);
                    }
                } else {
                    stack.push(MsgPackFrame::Array {
                        node_idx: arr_idx,
                        remaining: count,
                    });
                    current_parent = arr_idx;
                    pending_key = RawSpan::default();
                    continue 'parse_val;
                }
            }
            0x80..=0x8F | 0xDE | 0xDF => {
                let count = match tag {
                    0x80..=0x8F => (tag & 0x0F) as usize,
                    0xDE => u16::from_be_bytes(take_bytes(raw, &mut pos, 2)?.try_into().unwrap())
                        as usize,
                    _ => u32::from_be_bytes(take_bytes(raw, &mut pos, 4)?.try_into().unwrap())
                        as usize,
                };
                if count.saturating_mul(2) > raw.len() - pos {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        tag_pos,
                        "MessagePack map count exceeds remaining input bytes",
                    ));
                }
                if stack.len() >= max_depth {
                    return Err(Error::new(
                        ErrorCode::DepthLimitExceeded,
                        tag_pos,
                        "MessagePack map nesting exceeds max_depth",
                    ));
                }
                let map_idx = doc.as_deref_mut().map_or(0, |d| {
                    d.push_container(
                        NodeKind::Object,
                        current_parent,
                        pending_key,
                        false,
                        0,
                        false,
                    )
                });
                if count == 0 {
                    if let Some(d) = doc.as_deref_mut() {
                        d.close_container(map_idx);
                    }
                } else {
                    let kspan = parse_msgpack_key(raw, &mut pos, doc.as_deref_mut())?;
                    stack.push(MsgPackFrame::Map {
                        node_idx: map_idx,
                        remaining: count,
                    });
                    current_parent = map_idx;
                    pending_key = kspan;
                    continue 'parse_val;
                }
            }
        }

        loop {
            let Some(top) = stack.last_mut() else {
                if pos != raw.len() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        pos,
                        "trailing bytes after top-level MessagePack value",
                    ));
                }
                return Ok(());
            };
            match top {
                MsgPackFrame::Array {
                    node_idx,
                    remaining,
                } => {
                    *remaining -= 1;
                    let idx = *node_idx;
                    if *remaining == 0 {
                        stack.pop();
                        if let Some(d) = doc.as_deref_mut() {
                            d.close_container(idx);
                        }
                    } else {
                        current_parent = idx;
                        pending_key = RawSpan::default();
                        continue 'parse_val;
                    }
                }
                MsgPackFrame::Map {
                    node_idx,
                    remaining,
                } => {
                    *remaining -= 1;
                    let idx = *node_idx;
                    if *remaining == 0 {
                        stack.pop();
                        if let Some(d) = doc.as_deref_mut() {
                            d.close_container(idx);
                        }
                    } else {
                        let kspan = parse_msgpack_key(raw, &mut pos, doc.as_deref_mut())?;
                        current_parent = idx;
                        pending_key = kspan;
                        continue 'parse_val;
                    }
                }
            }
        }
    }
}

/// Validates a complete MessagePack wire stream without building a DOM tape.
pub fn validate_msgpack(raw: &[u8]) -> Result<()> {
    run_msgpack(raw, None, DEFAULT_TLV_MAX_DEPTH)
}

/// Parses MessagePack wire bytes into `doc`, borrowing string and binary payloads zero-copy.
pub fn parse_msgpack_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_msgpack(raw, Some(doc), DEFAULT_TLV_MAX_DEPTH)
}

fn write_msgpack_str(s: &str, out: &mut Vec<u8>) {
    let b = s.as_bytes();
    let n = b.len();
    if n <= 31 {
        out.push(0xA0 | (n as u8));
    } else if n <= u8::MAX as usize {
        out.push(0xD9);
        out.push(n as u8);
    } else if n <= u16::MAX as usize {
        out.push(0xDA);
        out.extend_from_slice(&(n as u16).to_be_bytes());
    } else {
        out.push(0xDB);
        out.extend_from_slice(&(n as u32).to_be_bytes());
    }
    out.extend_from_slice(b);
}

fn write_msgpack_bin(b: &[u8], out: &mut Vec<u8>) {
    let n = b.len();
    if n <= u8::MAX as usize {
        out.push(0xC4);
        out.push(n as u8);
    } else if n <= u16::MAX as usize {
        out.push(0xC5);
        out.extend_from_slice(&(n as u16).to_be_bytes());
    } else {
        out.push(0xC6);
        out.extend_from_slice(&(n as u32).to_be_bytes());
    }
    out.extend_from_slice(b);
}

/// Serializes any [`Node`] subtree into canonical compact MessagePack wire bytes using [`DocCursor`].
pub fn write_node_msgpack(node: Node<'_, '_>, out: &mut Vec<u8>) {
    let mut cursor = DocCursor::new(node, WalkOrder::Source, true);
    while let Some(ev) = cursor.next_event() {
        match ev {
            WalkEvent::BeginMap { children, .. } => {
                let n = children.count();
                if n <= 15 {
                    out.push(0x80 | (n as u8));
                } else if n <= u16::MAX as usize {
                    out.push(0xDE);
                    out.extend_from_slice(&(n as u16).to_be_bytes());
                } else {
                    out.push(0xDF);
                    out.extend_from_slice(&(n as u32).to_be_bytes());
                }
            }
            WalkEvent::MapKey { key, .. } => write_msgpack_str(key, out),
            WalkEvent::BeginSeq { children, .. } => {
                let n = children.count();
                if n <= 15 {
                    out.push(0x90 | (n as u8));
                } else if n <= u16::MAX as usize {
                    out.push(0xDC);
                    out.extend_from_slice(&(n as u16).to_be_bytes());
                } else {
                    out.push(0xDD);
                    out.extend_from_slice(&(n as u32).to_be_bytes());
                }
            }
            WalkEvent::EndMap { .. }
            | WalkEvent::SeqItem { .. }
            | WalkEvent::EndSeq { .. }
            | WalkEvent::BeginElem { .. }
            | WalkEvent::EndElem { .. } => {}
            WalkEvent::Scalar(n) => match n.kind() {
                NodeKind::Null => out.push(0xC0),
                NodeKind::Bool => out.push(if n.as_bool() == Some(true) {
                    0xC3
                } else {
                    0xC2
                }),
                NodeKind::Int => {
                    if let Some(u) = n.as_u64() {
                        if u <= 0x7F {
                            out.push(u as u8);
                        } else if u <= u8::MAX as u64 {
                            out.push(0xCC);
                            out.push(u as u8);
                        } else if u <= u16::MAX as u64 {
                            out.push(0xCD);
                            out.extend_from_slice(&(u as u16).to_be_bytes());
                        } else if u <= u32::MAX as u64 {
                            out.push(0xCE);
                            out.extend_from_slice(&(u as u32).to_be_bytes());
                        } else {
                            out.push(0xCF);
                            out.extend_from_slice(&u.to_be_bytes());
                        }
                    } else if let Some(i) = n.as_i64() {
                        if (-32..=0).contains(&i) {
                            out.push(i as i8 as u8);
                        } else if i >= i8::MIN as i64 {
                            out.push(0xD0);
                            out.push(i as i8 as u8);
                        } else if i >= i16::MIN as i64 {
                            out.push(0xD1);
                            out.extend_from_slice(&(i as i16).to_be_bytes());
                        } else if i >= i32::MIN as i64 {
                            out.push(0xD2);
                            out.extend_from_slice(&(i as i32).to_be_bytes());
                        } else {
                            out.push(0xD3);
                            out.extend_from_slice(&i.to_be_bytes());
                        }
                    } else {
                        write_msgpack_str(n.text(), out);
                    }
                }
                NodeKind::Float => {
                    let f = n.as_f64().unwrap_or(0.0);
                    out.push(0xCB);
                    out.extend_from_slice(&f.to_be_bytes());
                }
                NodeKind::Bytes => write_msgpack_bin(n.as_bytes().unwrap_or_default(), out),
                _ => write_msgpack_str(n.text(), out),
            },
        }
    }
}
