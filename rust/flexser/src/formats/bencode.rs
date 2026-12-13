// SPDX-License-Identifier: MIT

//! Canonical BEP-0003 Bencode wire grammar over `core::wire` and `core::model`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{
    Document, Format, KeyOrder, Node, NodeKind, NumLexKind, RawNumSpan, ValueSink, WalkEvent,
    WalkOrder, WireSpan,
};
use crate::core::wire::{
    DEFAULT_MAX_DEPTH, EmitBytes, PayloadUtf8, ReadScan, ReadWire, parse_canonical_i64,
    parse_canonical_usize, parse_wire_into, validate_wire, walk_node,
};

#[inline]
fn read_len_prefixed<'a>(scan: &mut ReadScan<'a>) -> Result<WireSpan<'a>> {
    let start = scan.pos;
    let colon_rel = scan.find_byte_bounded(b':', 24).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidSyntax,
            start,
            "missing ':' in Bencode byte-string length",
        )
    })?;
    let len = parse_canonical_usize(&scan.input[start..start + colon_rel]).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidNumber,
            start,
            "non-canonical Bencode byte-string length",
        )
    })?;
    scan.pos = start + colon_rel + 1;
    scan.take_slice(len, "truncated Bencode byte-string payload")
}

#[inline]
fn read_int<'a>(scan: &mut ReadScan<'a>, int_off: usize) -> Result<RawNumSpan<'a>> {
    let num_start = scan.pos;
    let end_rel = scan.find_byte_bounded(b'e', 32).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidNumber,
            int_off,
            "unterminated Bencode integer",
        )
    })?;
    let digits = &scan.input[num_start..num_start + end_rel];
    let _ = parse_canonical_i64(digits, false).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidNumber,
            int_off,
            "non-canonical BEP-0003 Bencode integer",
        )
    })?;
    scan.pos = num_start + end_rel + 1;
    let kind = if digits[0] == b'-' {
        NumLexKind::SIntDec
    } else {
        NumLexKind::UIntDec
    };
    Ok(RawNumSpan {
        raw: digits,
        offset: num_start as u32,
        kind,
    })
}

fn read_value<'a, S: ValueSink<'a>>(w: &mut ReadWire<'_, 'a, S>) -> Result<()> {
    let off = w.scan.pos;
    let Some(tag) = w.scan.peek() else {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            off,
            "unexpected EOF expecting Bencode value",
        ));
    };
    match tag {
        b'i' => {
            w.scan.pos += 1;
            let num = read_int(&mut w.scan, off)?;
            w.sink.number_raw(num)
        }
        b'0'..=b'9' => {
            let span = read_len_prefixed(&mut w.scan)?;
            w.emit_payload(span, PayloadUtf8::Utf8OrBytes)
        }
        b'l' => {
            w.scan.pos += 1;
            w.terminated_seq_byte(b'e', off, "unclosed Bencode list", read_value)
        }
        b'd' => {
            w.scan.pos += 1;
            w.terminated_map_byte(
                b'e',
                KeyOrder::LexBytes,
                off,
                "unclosed Bencode dictionary",
                |w| {
                    if !w.scan.peek().is_some_and(|b| b.is_ascii_digit()) {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            w.scan.pos,
                            "Bencode dictionary key must be a byte string",
                        ));
                    }
                    let key = read_len_prefixed(&mut w.scan)?;
                    w.sink.key_wire(key)?;
                    read_value(w)
                },
            )
        }
        _ => Err(Error::new(
            ErrorCode::InvalidSyntax,
            off,
            "unexpected tag byte in Bencode stream",
        )),
    }
}

fn read_doc<'a, S: ValueSink<'a>>(w: &mut ReadWire<'_, 'a, S>) -> Result<()> {
    if w.scan.is_eof() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            0,
            "empty Bencode input",
        ));
    }
    read_value(w)?;
    w.scan
        .ensure_eof("trailing bytes after top-level Bencode value")
}

#[inline]
fn emit_bytes_str(em: &mut EmitBytes<'_>, payload: &[u8]) {
    em.push_ascii_u64(payload.len() as u64);
    em.push_byte(b':');
    em.push_slice(payload);
}

fn emit_node(node: Node<'_, '_>, out: &mut Vec<u8>) {
    let mut em = EmitBytes::new(out);
    walk_node(node, WalkOrder::LexBytes, true, |ev| match ev {
        WalkEvent::BeginMap { .. } => em.push_byte(b'd'),
        WalkEvent::MapKey { raw_key, .. } => emit_bytes_str(&mut em, raw_key),
        WalkEvent::EndMap { .. } | WalkEvent::EndSeq { .. } => em.push_byte(b'e'),
        WalkEvent::BeginSeq { .. } => em.push_byte(b'l'),
        WalkEvent::Scalar(n) => match n.kind() {
            NodeKind::Int => {
                if let Some(i) = n.as_i64() {
                    em.push_byte(b'i');
                    em.push_ascii_i64(i);
                    em.push_byte(b'e');
                } else {
                    emit_bytes_str(&mut em, n.text().as_bytes());
                }
            }
            NodeKind::Bool => {
                em.push_slice(if n.as_bool() == Some(true) {
                    b"i1e"
                } else {
                    b"i0e"
                });
            }
            _ => emit_bytes_str(&mut em, n.as_bytes().unwrap_or_default()),
        },
        _ => {}
    });
}

/// Validates canonical BEP-0003 Bencode without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_wire(raw, DEFAULT_MAX_DEPTH, read_doc)
}

/// Parses canonical BEP-0003 Bencode into a reusable [`Document`].
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_wire_into(doc, raw, Format::Bencode, DEFAULT_MAX_DEPTH, read_doc)
}

/// Parses canonical BEP-0003 Bencode into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical BEP-0003 Bencode wire bytes.
pub fn write_bytes(doc: &Document<'_>) -> Vec<u8> {
    let mut out = Vec::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        emit_node(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into canonical BEP-0003 Bencode wire bytes.
pub fn write_node(node: Node<'_, '_>) -> Vec<u8> {
    let mut out = Vec::new();
    emit_node(node, &mut out);
    out
}
