// SPDX-License-Identifier: MIT

//! `fearless_simd` structural scanners and margin-safe [`SafeInputWindow`].
//! Strictly contained inside `core` (`strict-rust-simd-containment` in `policy.toml`).

use fearless_simd::prelude::*;
use fearless_simd::{Level, Simd, dispatch};

/// Bounds-checked input window supporting zero-padded 8-byte SWAR loads (`core/dsl.hpp`).
#[derive(Clone, Copy, Debug)]
pub struct SafeInputWindow<'a> {
    buf: &'a [u8],
}

impl<'a> SafeInputWindow<'a> {
    /// Wraps `buf` in a [`SafeInputWindow`].
    #[inline(always)]
    pub const fn new(buf: &'a [u8]) -> Self {
        Self { buf }
    }

    /// Underlying byte length.
    #[inline(always)]
    pub const fn len(&self) -> usize {
        self.buf.len()
    }

    /// Returns `true` when `len() == 0`.
    #[inline(always)]
    pub const fn is_empty(&self) -> bool {
        self.buf.is_empty()
    }

    /// Loads up to 8 bytes at `pos`, zero-padding near EOF without out-of-bounds reads.
    #[inline(always)]
    pub fn load_u64_padded(&self, pos: usize) -> u64 {
        let Some(rem) = self.buf.get(pos..) else {
            return 0;
        };
        let mut arr = [0u8; 8];
        let n = rem.len().min(8);
        arr[..n].copy_from_slice(&rem[..n]);
        u64::from_le_bytes(arr)
    }
}

#[inline(always)]
fn scan_string_plain_simd<S: Simd>(simd: S, bytes: &[u8]) -> usize {
    let lanes = S::u8s::LEN;
    let mut offset = 0usize;
    let quote = S::u8s::splat(simd, b'"');
    let backslash = S::u8s::splat(simd, b'\\');
    let ctrl_limit = S::u8s::splat(simd, 0x20);

    while offset + lanes <= bytes.len() {
        let chunk = S::u8s::from_slice(simd, &bytes[offset..offset + lanes]);
        let hit = chunk.simd_eq(quote) | chunk.simd_eq(backslash) | chunk.simd_lt(ctrl_limit);
        let mask = hit.to_bitmask();
        if mask != 0 {
            return offset + mask.trailing_zeros() as usize;
        }
        offset += lanes;
    }
    while offset < bytes.len() {
        let b = bytes[offset];
        if b == b'"' || b == b'\\' || b < 0x20 {
            return offset;
        }
        offset += 1;
    }
    offset
}

#[inline(always)]
fn scan_byte_simd<S: Simd>(simd: S, bytes: &[u8], needle: u8) -> Option<usize> {
    let lanes = S::u8s::LEN;
    let mut offset = 0usize;
    let vn = S::u8s::splat(simd, needle);

    while offset + lanes <= bytes.len() {
        let chunk = S::u8s::from_slice(simd, &bytes[offset..offset + lanes]);
        let mask = chunk.simd_eq(vn).to_bitmask();
        if mask != 0 {
            return Some(offset + mask.trailing_zeros() as usize);
        }
        offset += lanes;
    }
    while offset < bytes.len() {
        if bytes[offset] == needle {
            return Some(offset);
        }
        offset += 1;
    }
    None
}

/// Returns the index of the first `"`, `\`, or control byte (`< 0x20`) in `bytes`.
#[inline(always)]
pub(crate) fn find_string_stop(level: Level, bytes: &[u8]) -> usize {
    if bytes.len() < 16 {
        let mut i = 0;
        while i < bytes.len() {
            let b = bytes[i];
            if b == b'"' || b == b'\\' || b < 0x20 {
                return i;
            }
            i += 1;
        }
        return i;
    }
    dispatch!(level, simd => scan_string_plain_simd(simd, bytes))
}

/// Returns the relative offset of `needle` in `bytes`, if any.
#[inline(always)]
pub(crate) fn find_byte(level: Level, bytes: &[u8], needle: u8) -> Option<usize> {
    if bytes.len() < 16 {
        return bytes.iter().position(|&b| b == needle);
    }
    dispatch!(level, simd => scan_byte_simd(simd, bytes, needle))
}

/// Returns the relative offset of the next `\n` byte in `bytes`, if any.
#[inline(always)]
pub(crate) fn find_newline(level: Level, bytes: &[u8]) -> Option<usize> {
    find_byte(level, bytes, b'\n')
}

/// Skips RFC 8259 ASCII whitespace (`' '`, `'\t'`, `'\n'`, `'\r'`).
#[inline(always)]
pub(crate) fn skip_ws(bytes: &[u8], mut pos: usize) -> usize {
    while pos < bytes.len() {
        match bytes[pos] {
            b' ' | b'\n' | b'\r' | b'\t' => pos += 1,
            _ => break,
        }
    }
    pos
}
