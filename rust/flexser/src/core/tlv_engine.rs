// SPDX-License-Identifier: MIT

//! Binary TLV and delimited netstring engine synchronized with C++ `core/tlv_engine.hpp`
//! (`msgpack`, `bencode`).

use crate::core::binary_stream::{read_be16, read_be32};
use crate::core::error::{Error, ErrorCode, Result};
use crate::core::tape::ValueSink;

/// Parses a binary MessagePack stream into `sink`.
pub fn parse_msgpack_core(input: &[u8], sink: &mut impl ValueSink) -> Result<()> {
    let mut pos = 0usize;
    parse_mp_val(input, &mut pos, 0, sink)?;
    if pos != input.len() {
        return Err(Error::new(ErrorCode::TrailingBytes, pos));
    }
    Ok(())
}

fn parse_mp_val(buf: &[u8], pos: &mut usize, depth: u32, sink: &mut impl ValueSink) -> Result<()> {
    if depth >= 512 {
        return Err(Error::new(ErrorCode::DepthLimitExceeded, *pos));
    }
    let tag_off = *pos;
    let tag = *buf
        .get(*pos)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    *pos += 1;
    match tag {
        0x00..=0x7F => sink.on_i64(i64::from(tag)),
        0xE0..=0xFF => sink.on_i64(i64::from(tag as i8)),
        0x80..=0x8F => parse_mp_map(buf, pos, (tag & 0x0F) as usize, depth + 1, sink),
        0x90..=0x9F => parse_mp_arr(buf, pos, (tag & 0x0F) as usize, depth + 1, sink),
        0xA0..=0xBF => parse_mp_str(buf, pos, (tag & 0x1F) as usize, sink),
        0xC0 => sink.on_null(),
        0xC1 => Err(Error::new(ErrorCode::InvalidSyntax, tag_off)),
        0xC2 => sink.on_bool(false),
        0xC3 => sink.on_bool(true),
        0xC4 => {
            let n = read_u8_adv(buf, pos)? as usize;
            parse_mp_bin(buf, pos, n, sink)
        }
        0xC5 => {
            let n = read_be16(buf, *pos)? as usize;
            *pos += 2;
            parse_mp_bin(buf, pos, n, sink)
        }
        0xC6 => {
            let n = read_be32(buf, *pos)? as usize;
            *pos += 4;
            parse_mp_bin(buf, pos, n, sink)
        }
        0xCA => {
            let bits = read_be32(buf, *pos)?;
            *pos += 4;
            sink.on_f64(f64::from(f32::from_bits(bits)))
        }
        0xCB => {
            let s = buf
                .get(*pos..*pos + 8)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
            *pos += 8;
            let mut a = [0u8; 8];
            a.copy_from_slice(s);
            sink.on_f64(f64::from_bits(u64::from_be_bytes(a)))
        }
        0xCC => sink.on_i64(i64::from(read_u8_adv(buf, pos)?)),
        0xCD => {
            let v = read_be16(buf, *pos)?;
            *pos += 2;
            sink.on_i64(i64::from(v))
        }
        0xCE => {
            let v = read_be32(buf, *pos)?;
            *pos += 4;
            sink.on_i64(i64::from(v))
        }
        0xCF => {
            let s = buf
                .get(*pos..*pos + 8)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
            *pos += 8;
            let mut a = [0u8; 8];
            a.copy_from_slice(s);
            let uv = u64::from_be_bytes(a);
            sink.on_i64(
                i64::try_from(uv).map_err(|_| Error::new(ErrorCode::InvalidNumber, tag_off))?,
            )
        }
        0xD0 => sink.on_i64(i64::from(read_u8_adv(buf, pos)? as i8)),
        0xD1 => {
            let v = read_be16(buf, *pos)? as i16;
            *pos += 2;
            sink.on_i64(i64::from(v))
        }
        0xD2 => {
            let v = read_be32(buf, *pos)? as i32;
            *pos += 4;
            sink.on_i64(i64::from(v))
        }
        0xD3 => {
            let s = buf
                .get(*pos..*pos + 8)
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
            *pos += 8;
            let mut a = [0u8; 8];
            a.copy_from_slice(s);
            sink.on_i64(i64::from_be_bytes(a))
        }
        0xD4..=0xD8 => {
            let _et = read_u8_adv(buf, pos)?;
            parse_mp_bin(buf, pos, 1usize << (tag - 0xD4), sink)
        }
        0xC7 => {
            let n = read_u8_adv(buf, pos)? as usize;
            let _et = read_u8_adv(buf, pos)?;
            parse_mp_bin(buf, pos, n, sink)
        }
        0xC8 => {
            let n = read_be16(buf, *pos)? as usize;
            *pos += 2;
            let _et = read_u8_adv(buf, pos)?;
            parse_mp_bin(buf, pos, n, sink)
        }
        0xC9 => {
            let n = read_be32(buf, *pos)? as usize;
            *pos += 4;
            let _et = read_u8_adv(buf, pos)?;
            parse_mp_bin(buf, pos, n, sink)
        }
        0xD9 => {
            let n = read_u8_adv(buf, pos)? as usize;
            parse_mp_str(buf, pos, n, sink)
        }
        0xDA => {
            let n = read_be16(buf, *pos)? as usize;
            *pos += 2;
            parse_mp_str(buf, pos, n, sink)
        }
        0xDB => {
            let n = read_be32(buf, *pos)? as usize;
            *pos += 4;
            parse_mp_str(buf, pos, n, sink)
        }
        0xDC => {
            let n = read_be16(buf, *pos)? as usize;
            *pos += 2;
            parse_mp_arr(buf, pos, n, depth + 1, sink)
        }
        0xDD => {
            let n = read_be32(buf, *pos)? as usize;
            *pos += 4;
            parse_mp_arr(buf, pos, n, depth + 1, sink)
        }
        0xDE => {
            let n = read_be16(buf, *pos)? as usize;
            *pos += 2;
            parse_mp_map(buf, pos, n, depth + 1, sink)
        }
        0xDF => {
            let n = read_be32(buf, *pos)? as usize;
            *pos += 4;
            parse_mp_map(buf, pos, n, depth + 1, sink)
        }
    }
}

#[inline]
fn read_u8_adv(buf: &[u8], pos: &mut usize) -> Result<u8> {
    let b = *buf
        .get(*pos)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    *pos += 1;
    Ok(b)
}

fn parse_mp_str(buf: &[u8], pos: &mut usize, n: usize, sink: &mut impl ValueSink) -> Result<()> {
    let end = pos
        .checked_add(n)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    let raw = buf
        .get(*pos..end)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    let s = std::str::from_utf8(raw).map_err(|_| Error::new(ErrorCode::InvalidUtf8, *pos))?;
    *pos = end;
    sink.on_str(s)
}

fn parse_mp_bin(buf: &[u8], pos: &mut usize, n: usize, sink: &mut impl ValueSink) -> Result<()> {
    let end = pos
        .checked_add(n)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    let raw = buf
        .get(*pos..end)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    *pos = end;
    sink.on_bytes(raw)
}

fn parse_mp_arr(
    buf: &[u8],
    pos: &mut usize,
    n: usize,
    depth: u32,
    sink: &mut impl ValueSink,
) -> Result<()> {
    let tok = sink.begin_array()?;
    for _ in 0..n {
        parse_mp_val(buf, pos, depth, sink)?;
    }
    sink.end_array(tok, n as u32)
}

fn parse_mp_map(
    buf: &[u8],
    pos: &mut usize,
    n: usize,
    depth: u32,
    sink: &mut impl ValueSink,
) -> Result<()> {
    let tok = sink.begin_object()?;
    for _ in 0..n {
        let key_tag = *buf
            .get(*pos)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
        let klen = match key_tag {
            0xA0..=0xBF => {
                *pos += 1;
                (key_tag & 0x1F) as usize
            }
            0xD9 => {
                *pos += 1;
                read_u8_adv(buf, pos)? as usize
            }
            0xDA => {
                *pos += 1;
                let l = read_be16(buf, *pos)? as usize;
                *pos += 2;
                l
            }
            0xDB => {
                *pos += 1;
                let l = read_be32(buf, *pos)? as usize;
                *pos += 4;
                l
            }
            _ => return Err(Error::new(ErrorCode::InvalidSyntax, *pos)),
        };
        let end = pos
            .checked_add(klen)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
        let raw = buf
            .get(*pos..end)
            .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
        let key = std::str::from_utf8(raw).map_err(|_| Error::new(ErrorCode::InvalidUtf8, *pos))?;
        *pos = end;
        sink.on_key(key)?;
        parse_mp_val(buf, pos, depth, sink)?;
    }
    sink.end_object(tok, n as u32)
}

/// Parses a BEP-0003 Bencode stream into `sink` (enforcing sorted dictionary keys & canonical integers).
pub fn parse_bencode_core(input: &[u8], sink: &mut impl ValueSink) -> Result<()> {
    let mut pos = 0usize;
    parse_ben_val(input, &mut pos, 0, sink)?;
    if pos != input.len() {
        return Err(Error::new(ErrorCode::TrailingBytes, pos));
    }
    Ok(())
}

fn parse_ben_val(buf: &[u8], pos: &mut usize, depth: u32, sink: &mut impl ValueSink) -> Result<()> {
    if depth >= 512 {
        return Err(Error::new(ErrorCode::DepthLimitExceeded, *pos));
    }
    let b = *buf
        .get(*pos)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
    match b {
        b'i' => {
            let start = *pos + 1;
            let rel_e = buf[start..]
                .iter()
                .position(|&c| c == b'e')
                .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, *pos))?;
            let digits = &buf[start..start + rel_e];
            if digits.is_empty()
                || digits == b"-0"
                || (digits.len() > 1 && digits[0] == b'0')
                || (digits.len() > 2 && digits[0] == b'-' && digits[1] == b'0')
            {
                return Err(Error::new(ErrorCode::InvalidNumber, start));
            }
            let iv = std::str::from_utf8(digits)
                .ok()
                .and_then(|s| s.parse::<i64>().ok())
                .ok_or_else(|| Error::new(ErrorCode::InvalidNumber, start))?;
            *pos = start + rel_e + 1;
            sink.on_i64(iv)
        }
        b'l' => {
            *pos += 1;
            let tok = sink.begin_array()?;
            let mut cnt = 0u32;
            while buf.get(*pos) != Some(&b'e') {
                if *pos >= buf.len() {
                    return Err(Error::new(ErrorCode::UnexpectedEof, *pos));
                }
                parse_ben_val(buf, pos, depth + 1, sink)?;
                cnt += 1;
            }
            *pos += 1;
            sink.end_array(tok, cnt)
        }
        b'd' => {
            *pos += 1;
            let tok = sink.begin_object()?;
            let mut pairs = 0u32;
            let mut prev_key: Option<&[u8]> = None;
            while buf.get(*pos) != Some(&b'e') {
                if *pos >= buf.len() {
                    return Err(Error::new(ErrorCode::UnexpectedEof, *pos));
                }
                let koff = *pos;
                let kbytes = read_ben_bytes(buf, pos)?;
                if let Some(pk) = prev_key
                    && kbytes <= pk
                {
                    return Err(Error::new(ErrorCode::InvalidSyntax, koff));
                }
                prev_key = Some(kbytes);
                let kstr = std::str::from_utf8(kbytes)
                    .map_err(|_| Error::new(ErrorCode::InvalidUtf8, koff))?;
                sink.on_key(kstr)?;
                parse_ben_val(buf, pos, depth + 1, sink)?;
                pairs += 1;
            }
            *pos += 1;
            sink.end_object(tok, pairs)
        }
        b'0'..=b'9' => {
            let koff = *pos;
            let raw = read_ben_bytes(buf, pos)?;
            match std::str::from_utf8(raw) {
                Ok(s) => sink.on_str(s),
                Err(_) => {
                    let _ = koff;
                    sink.on_bytes(raw)
                }
            }
        }
        _ => Err(Error::new(ErrorCode::InvalidSyntax, *pos)),
    }
}

fn read_ben_bytes<'a>(buf: &'a [u8], pos: &mut usize) -> Result<&'a [u8]> {
    let start = *pos;
    let rel_c = buf[start..]
        .iter()
        .position(|&c| c == b':')
        .ok_or_else(|| Error::new(ErrorCode::InvalidSyntax, start))?;
    let len_digits = &buf[start..start + rel_c];
    if len_digits.is_empty() || (len_digits.len() > 1 && len_digits[0] == b'0') {
        return Err(Error::new(ErrorCode::InvalidNumber, start));
    }
    let n = std::str::from_utf8(len_digits)
        .ok()
        .and_then(|s| s.parse::<usize>().ok())
        .ok_or_else(|| Error::new(ErrorCode::InvalidNumber, start))?;
    let bstart = start + rel_c + 1;
    let bend = bstart
        .checked_add(n)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, bstart))?;
    let out = buf
        .get(bstart..bend)
        .ok_or_else(|| Error::new(ErrorCode::UnexpectedEof, bstart))?;
    *pos = bend;
    Ok(out)
}
