// SPDX-License-Identifier: MIT

//! Portable `fearless_simd` structural byte scanners strictly contained inside `src/core/`
//! (`strict-rust-simd-containment` in `policy.toml`).

use fearless_simd::prelude::*;
use fearless_simd::{Level, Simd, dispatch};

use crate::core::error::{Error, ErrorCode, Result};

/// Strips an optional leading UTF-8 BOM (`0xEF 0xBB 0xBF`), returning `(stripped_slice, bom_len)`.
#[inline]
pub fn strip_utf8_bom(src: &[u8]) -> (&[u8], usize) {
    if src.starts_with(&[0xEF, 0xBB, 0xBF]) {
        (&src[3..], 3)
    } else {
        (src, 0)
    }
}

/// Validates `bytes` as strict RFC 3629 UTF-8, reporting the exact offending byte offset.
#[inline]
pub fn validate_utf8_at(bytes: &[u8], base_offset: usize) -> Result<&str> {
    std::str::from_utf8(bytes).map_err(|e| {
        Error::new(
            ErrorCode::InvalidUtf8,
            base_offset + e.valid_up_to(),
            "invalid UTF-8",
        )
    })
}

#[inline(always)]
fn scan_quoted_stop_simd<S: Simd>(simd: S, bytes: &[u8], quote_byte: u8) -> usize {
    let lanes = S::u8s::LEN;
    let mut off = 0usize;
    let v_q = S::u8s::splat(simd, quote_byte);
    let v_bs = S::u8s::splat(simd, b'\\');
    let v_ctrl = S::u8s::splat(simd, 0x20);

    while off + lanes <= bytes.len() {
        let chunk = S::u8s::from_slice(simd, &bytes[off..off + lanes]);
        let hit = chunk.simd_eq(v_q) | chunk.simd_eq(v_bs) | chunk.simd_lt(v_ctrl);
        let mask = hit.to_bitmask();
        if mask != 0 {
            return off + mask.trailing_zeros() as usize;
        }
        off += lanes;
    }
    while off < bytes.len() {
        let b = bytes[off];
        if b == quote_byte || b == b'\\' || b < 0x20 {
            return off;
        }
        off += 1;
    }
    off
}

#[inline(always)]
fn scan_byte_simd<S: Simd>(simd: S, bytes: &[u8], needle: u8) -> Option<usize> {
    let lanes = S::u8s::LEN;
    let mut off = 0usize;
    let v_n = S::u8s::splat(simd, needle);

    while off + lanes <= bytes.len() {
        let chunk = S::u8s::from_slice(simd, &bytes[off..off + lanes]);
        let mask = chunk.simd_eq(v_n).to_bitmask();
        if mask != 0 {
            return Some(off + mask.trailing_zeros() as usize);
        }
        off += lanes;
    }
    while off < bytes.len() {
        if bytes[off] == needle {
            return Some(off);
        }
        off += 1;
    }
    None
}

#[inline(always)]
fn scan_xml_text_lt_simd<S: Simd>(simd: S, bytes: &[u8]) -> (usize, bool) {
    let lanes = S::u8s::LEN;
    let mut off = 0usize;
    let mut has_amp_or_cr = false;
    let v_lt = S::u8s::splat(simd, b'<');
    let v_amp = S::u8s::splat(simd, b'&');
    let v_cr = S::u8s::splat(simd, b'\r');

    while off + lanes <= bytes.len() {
        let chunk = S::u8s::from_slice(simd, &bytes[off..off + lanes]);
        let lt_mask = chunk.simd_eq(v_lt).to_bitmask();
        let ac_mask = (chunk.simd_eq(v_amp) | chunk.simd_eq(v_cr)).to_bitmask();
        if lt_mask != 0 {
            let hit = lt_mask.trailing_zeros() as usize;
            let prefix_mask = if hit == 0 {
                0u64
            } else if hit >= 64 {
                u64::MAX
            } else {
                (1u64 << hit) - 1
            };
            if (ac_mask & prefix_mask) != 0 {
                has_amp_or_cr = true;
            }
            return (off + hit, has_amp_or_cr);
        }
        if ac_mask != 0 {
            has_amp_or_cr = true;
        }
        off += lanes;
    }
    while off < bytes.len() {
        let b = bytes[off];
        if b == b'<' {
            break;
        }
        if b == b'&' || b == b'\r' {
            has_amp_or_cr = true;
        }
        off += 1;
    }
    (off, has_amp_or_cr)
}

/// Returns the offset of the first `quote_byte`, `\`, or control byte (`< 0x20`) in `bytes`.
#[inline(always)]
pub(crate) fn find_quoted_stop(level: Level, bytes: &[u8], quote_byte: u8) -> usize {
    if bytes.len() < 16 {
        let mut i = 0usize;
        while i < bytes.len() {
            let b = bytes[i];
            if b == quote_byte || b == b'\\' || b < 0x20 {
                return i;
            }
            i += 1;
        }
        return i;
    }
    dispatch!(level, simd => scan_quoted_stop_simd(simd, bytes, quote_byte))
}

/// Returns the relative offset of `needle` in `bytes`, if present.
#[inline(always)]
pub(crate) fn find_byte(level: Level, bytes: &[u8], needle: u8) -> Option<usize> {
    if bytes.len() < 16 {
        return bytes.iter().position(|&b| b == needle);
    }
    dispatch!(level, simd => scan_byte_simd(simd, bytes, needle))
}

/// Scans XML character data for `<`, tracking whether `&` or `\r` appeared before `<`.
#[inline(always)]
pub(crate) fn scan_xml_text_until_lt(level: Level, bytes: &[u8]) -> (usize, bool) {
    if bytes.len() < 16 {
        let mut i = 0usize;
        let mut ac = false;
        while i < bytes.len() {
            let b = bytes[i];
            if b == b'<' {
                break;
            }
            if b == b'&' || b == b'\r' {
                ac = true;
            }
            i += 1;
        }
        return (i, ac);
    }
    dispatch!(level, simd => scan_xml_text_lt_simd(simd, bytes))
}

/// Skips RFC 8259 ASCII whitespace (`' '`, `'\t'`, `'\n'`, `'\r'`).
#[inline(always)]
pub(crate) fn skip_json_ws(bytes: &[u8], mut pos: usize) -> usize {
    while pos < bytes.len() {
        match bytes[pos] {
            b' ' | b'\n' | b'\r' | b'\t' => pos += 1,
            _ => break,
        }
    }
    pos
}
