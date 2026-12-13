// SPDX-License-Identifier: MIT

//! Binary MessagePack wire grammar over `core::wire` and `core::model`.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{
    Document, Format, KeyOrder, Node, NodeKind, ValueSink, WalkEvent, WalkOrder,
};
use crate::core::wire::{
    DEFAULT_MAX_DEPTH, EmitBytes, Endian, PayloadUtf8, ReadScan, ReadWire, parse_wire_into,
    validate_wire, walk_node,
};

const MP_EOF: &str = "truncated MessagePack payload";

#[inline]
fn read_be_len(scan: &mut ReadScan<'_>, width_log2: u8) -> Result<usize> {
    Ok(match width_log2 {
        0 => scan.read_u8(MP_EOF)? as usize,
        1 => scan.read_u16(Endian::Big, MP_EOF)? as usize,
        _ => scan.read_u32(Endian::Big, MP_EOF)? as usize,
    })
}

#[inline]
fn read_be_uint(scan: &mut ReadScan<'_>, tag: u8) -> Result<u64> {
    Ok(match tag {
        0x00..=0x7F => u64::from(tag),
        0xCC => u64::from(scan.read_u8(MP_EOF)?),
        0xCD => u64::from(scan.read_u16(Endian::Big, MP_EOF)?),
        0xCE => u64::from(scan.read_u32(Endian::Big, MP_EOF)?),
        _ => scan.read_u64(Endian::Big, MP_EOF)?,
    })
}

#[inline]
fn read_be_sint(scan: &mut ReadScan<'_>, tag: u8) -> Result<i64> {
    Ok(match tag {
        0xE0..=0xFF => i64::from(tag as i8),
        0xD0 => i64::from(scan.read_i8(MP_EOF)?),
        0xD1 => i64::from(scan.read_i16(Endian::Big, MP_EOF)?),
        0xD2 => i64::from(scan.read_i32(Endian::Big, MP_EOF)?),
        _ => scan.read_i64(Endian::Big, MP_EOF)?,
    })
}

#[inline]
fn read_map_key<'a, S: ValueSink<'a>>(w: &mut ReadWire<'_, 'a, S>) -> Result<()> {
    let tag_pos = w.scan.pos;
    let tag = w
        .scan
        .next_byte("unexpected EOF expecting MessagePack map key")?;
    match tag {
        0xA0..=0xBF | 0xD9..=0xDB => {
            let len = if tag <= 0xBF {
                (tag & 0x1F) as usize
            } else {
                read_be_len(&mut w.scan, tag - 0xD9)?
            };
            let span = w.scan.take_utf8(len, MP_EOF)?;
            w.sink.key_wire(span)
        }
        0x00..=0x7F | 0xCC..=0xCF => {
            let v = read_be_uint(&mut w.scan, tag)?;
            w.key_u64(v, tag_pos)
        }
        0xE0..=0xFF | 0xD0..=0xD3 => {
            let v = read_be_sint(&mut w.scan, tag)?;
            w.key_i64(v, tag_pos)
        }
        _ => Err(Error::new(
            ErrorCode::TypeMismatch,
            tag_pos,
            "unsupported non-scalar MessagePack map key",
        )),
    }
}

fn read_value<'a, S: ValueSink<'a>>(w: &mut ReadWire<'_, 'a, S>) -> Result<()> {
    let tag_pos = w.scan.pos;
    let tag = w
        .scan
        .next_byte("unexpected EOF expecting MessagePack value")?;
    match tag {
        0x00..=0x7F | 0xCC..=0xCF => {
            let v = read_be_uint(&mut w.scan, tag)?;
            w.uint_val(v, tag_pos)
        }
        0xE0..=0xFF | 0xD0..=0xD3 => {
            let v = read_be_sint(&mut w.scan, tag)?;
            w.int_val(v, tag_pos)
        }
        0xC0 => w.sink.null(tag_pos),
        0xC1 => Err(Error::new(
            ErrorCode::InvalidSyntax,
            tag_pos,
            "reserved MessagePack tag 0xC1",
        )),
        0xC2 | 0xC3 => w.sink.bool_val(tag == 0xC3, tag_pos),
        0xCA => {
            let v = w.scan.read_f32(Endian::Big, MP_EOF)?;
            w.float_val(f64::from(v), tag_pos)
        }
        0xCB => {
            let v = w.scan.read_f64(Endian::Big, MP_EOF)?;
            w.float_val(v, tag_pos)
        }
        0xA0..=0xBF | 0xD9..=0xDB => {
            let len = if tag <= 0xBF {
                (tag & 0x1F) as usize
            } else {
                read_be_len(&mut w.scan, tag - 0xD9)?
            };
            w.take_and_emit(len, PayloadUtf8::StrictUtf8, MP_EOF)
        }
        0xC4..=0xC6 => {
            let len = read_be_len(&mut w.scan, tag - 0xC4)?;
            w.take_and_emit(len, PayloadUtf8::RawBytes, MP_EOF)
        }
        0xC7..=0xC9 | 0xD4..=0xD8 => {
            let len = if tag >= 0xD4 {
                1_usize << (tag - 0xD4)
            } else {
                read_be_len(&mut w.scan, tag - 0xC7)?
            };
            let _ext_type = w.scan.read_u8(MP_EOF)?;
            w.take_and_emit(len, PayloadUtf8::RawBytes, MP_EOF)
        }
        0x90..=0x9F | 0xDC | 0xDD => {
            let count = if tag <= 0x9F {
                (tag & 0x0F) as usize
            } else {
                read_be_len(&mut w.scan, tag - 0xDB)?
            };
            if count > w.scan.remaining() {
                return Err(Error::new(
                    ErrorCode::UnexpectedEof,
                    tag_pos,
                    "MessagePack array count exceeds remaining input bytes",
                ));
            }
            w.counted_seq(count, tag_pos, read_value)
        }
        0x80..=0x8F | 0xDE | 0xDF => {
            let count = if tag <= 0x8F {
                (tag & 0x0F) as usize
            } else {
                read_be_len(&mut w.scan, tag - 0xDD)?
            };
            if count.saturating_mul(2) > w.scan.remaining() {
                return Err(Error::new(
                    ErrorCode::UnexpectedEof,
                    tag_pos,
                    "MessagePack map count exceeds remaining input bytes",
                ));
            }
            w.counted_map(count, KeyOrder::Source, tag_pos, |w| {
                read_map_key(w)?;
                read_value(w)
            })
        }
    }
}

fn read_doc<'a, S: ValueSink<'a>>(w: &mut ReadWire<'_, 'a, S>) -> Result<()> {
    if w.scan.is_eof() {
        return Err(Error::new(
            ErrorCode::UnexpectedEof,
            0,
            "empty MessagePack input",
        ));
    }
    read_value(w)?;
    w.scan
        .ensure_eof("trailing bytes after top-level MessagePack value")
}

#[inline]
fn emit_varlen_hdr(em: &mut EmitBytes<'_>, tag8: u8, n: usize) {
    if n <= u8::MAX as usize {
        em.push_slice(&[tag8, n as u8]);
    } else if n <= u16::MAX as usize {
        em.push_tag_u16(tag8 + 1, n as u16, Endian::Big);
    } else {
        em.push_tag_u32(tag8 + 2, n as u32, Endian::Big);
    }
}

#[inline]
fn emit_str(em: &mut EmitBytes<'_>, s: &str) {
    let b = s.as_bytes();
    if b.len() <= 31 {
        em.push_byte(0xA0 | (b.len() as u8));
    } else {
        emit_varlen_hdr(em, 0xD9, b.len());
    }
    em.push_slice(b);
}

#[inline]
fn emit_counted_tag(em: &mut EmitBytes<'_>, fix_base: u8, tag16: u8, n: usize) {
    if n <= 15 {
        em.push_byte(fix_base | (n as u8));
    } else if n <= u16::MAX as usize {
        em.push_tag_u16(tag16, n as u16, Endian::Big);
    } else {
        em.push_tag_u32(tag16 + 1, n as u32, Endian::Big);
    }
}

#[inline]
fn emit_uint(em: &mut EmitBytes<'_>, u: u64) {
    match u {
        0..=0x7F => em.push_byte(u as u8),
        0x80..=0xFF => em.push_slice(&[0xCC, u as u8]),
        0x100..=0xFFFF => em.push_tag_u16(0xCD, u as u16, Endian::Big),
        0x1_0000..=0xFFFF_FFFF => em.push_tag_u32(0xCE, u as u32, Endian::Big),
        _ => em.push_tag_u64(0xCF, u, Endian::Big),
    }
}

fn emit_int(em: &mut EmitBytes<'_>, n: Node<'_, '_>) {
    if let Some(i) = n.as_i64() {
        match i {
            0.. => emit_uint(em, i as u64),
            -32..=-1 => em.push_byte(i as i8 as u8),
            -128..=-33 => em.push_slice(&[0xD0, i as i8 as u8]),
            -32_768..=-129 => em.push_tag_u16(0xD1, i as i16 as u16, Endian::Big),
            -2_147_483_648..=-32_769 => em.push_tag_u32(0xD2, i as i32 as u32, Endian::Big),
            _ => em.push_tag_u64(0xD3, i as u64, Endian::Big),
        }
    } else if let Some(u) = n.as_u64() {
        emit_uint(em, u);
    } else {
        emit_str(em, n.text());
    }
}

fn emit_node(node: Node<'_, '_>, out: &mut Vec<u8>) {
    let mut em = EmitBytes::new(out);
    walk_node(node, WalkOrder::Source, true, |ev| match ev {
        WalkEvent::BeginMap { children, .. } => {
            emit_counted_tag(&mut em, 0x80, 0xDE, children.count());
        }
        WalkEvent::MapKey { key, .. } => emit_str(&mut em, key),
        WalkEvent::BeginSeq { children, .. } => {
            emit_counted_tag(&mut em, 0x90, 0xDC, children.count());
        }
        WalkEvent::Scalar(n) => match n.kind() {
            NodeKind::Null => em.push_byte(0xC0),
            NodeKind::Bool => em.push_byte(if n.as_bool() == Some(true) {
                0xC3
            } else {
                0xC2
            }),
            NodeKind::Int => emit_int(&mut em, n),
            NodeKind::Float => {
                em.push_tag_u64(0xCB, n.as_f64().unwrap_or(0.0).to_bits(), Endian::Big);
            }
            NodeKind::Bytes => {
                let b = n.as_bytes().unwrap_or_default();
                emit_varlen_hdr(&mut em, 0xC4, b.len());
                em.push_slice(b);
            }
            _ => emit_str(&mut em, n.text()),
        },
        _ => {}
    });
}

/// Validates MessagePack wire bytes without constructing a DOM tape.
#[inline]
pub fn validate(raw: &[u8]) -> Result<()> {
    validate_wire(raw, DEFAULT_MAX_DEPTH, read_doc)
}

/// Parses MessagePack wire bytes into a reusable [`Document`] with zero-copy byte/string slices.
#[inline]
pub fn parse_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    parse_wire_into(doc, raw, Format::MsgPack, DEFAULT_MAX_DEPTH, read_doc)
}

/// Parses MessagePack wire bytes into a new zero-copy [`Document`].
#[inline]
pub fn parse(raw: &[u8]) -> Result<Document<'_>> {
    let mut doc = Document::new();
    parse_into(&mut doc, raw)?;
    Ok(doc)
}

/// Serializes any [`Document`] into canonical MessagePack wire bytes.
pub fn write_bytes(doc: &Document<'_>) -> Vec<u8> {
    let mut out = Vec::with_capacity(doc.raw_input().len() + 16);
    if let Some(root) = doc.root() {
        emit_node(root, &mut out);
    }
    out
}

/// Serializes a [`Node`] subtree into canonical MessagePack wire bytes.
pub fn write_node(node: Node<'_, '_>) -> Vec<u8> {
    let mut out = Vec::new();
    emit_node(node, &mut out);
    out
}
