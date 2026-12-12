// SPDX-License-Identifier: MIT

//! RFC 3629 UTF-8 chunk/stream validation, BOM stripping, UTF-16 surrogate pairing,
//! and fixed-width ASCII hexadecimal decoding.

use crate::core::error::{Error, ErrorCode, Result};

/// Strips an optional leading UTF-8 byte-order mark (`0xEF 0xBB 0xBF`), returning `(rest, bom_len)`.
#[inline]
#[must_use]
pub(in crate::core) fn strip_bom(src: &[u8]) -> (&[u8], usize) {
    if let Some(stripped) = src.strip_prefix(&[0xEF, 0xBB, 0xBF]) {
        (stripped, 3)
    } else {
        (src, 0)
    }
}

/// Validates `bytes` as strict RFC 3629 UTF-8 in a single pass, reporting the exact byte offset.
#[inline(always)]
pub(in crate::core) fn check_utf8_at(bytes: &[u8], base_offset: usize) -> Result<&str> {
    std::str::from_utf8(bytes).map_err(|e| {
        Error::new(
            ErrorCode::InvalidUtf8,
            base_offset + e.valid_up_to(),
            "invalid UTF-8",
        )
    })
}

/// Incremental 8-byte stack RFC 3629 UTF-8 validator across arbitrary byte chunks.
#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 streaming UTF-8 validator consumed by core::model::TextChunks in Proposal 0001"
    )
)]
#[derive(Clone, Copy, Debug, Default)]
pub(in crate::core) struct Utf8Stream {
    pending: [u8; 4],
    len: u8,
    failed: bool,
}

#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "Stratum 1 streaming UTF-8 methods consumed by core::model::TextChunks in Proposal 0001"
    )
)]
impl Utf8Stream {
    /// Creates a new stream in the initial valid state.
    #[inline]
    #[must_use]
    pub(in crate::core) const fn new() -> Self {
        Self {
            pending: [0; 4],
            len: 0,
            failed: false,
        }
    }

    /// Feeds `chunk` into the streaming validator, returning `false` immediately on malformed UTF-8.
    pub(in crate::core) fn push(&mut self, mut chunk: &[u8]) -> bool {
        if self.failed {
            return false;
        }
        if self.len > 0 {
            while self.len > 0 && !chunk.is_empty() {
                self.pending[self.len as usize] = chunk[0];
                self.len += 1;
                chunk = &chunk[1..];
                let slice = &self.pending[..self.len as usize];
                match std::str::from_utf8(slice) {
                    Ok(_) => {
                        self.len = 0;
                        break;
                    }
                    Err(e) if e.error_len().is_none() && self.len < 4 => {}
                    Err(_) => {
                        self.failed = true;
                        return false;
                    }
                }
            }
        }
        if chunk.is_empty() {
            return true;
        }
        match std::str::from_utf8(chunk) {
            Ok(_) => true,
            Err(e) => {
                if e.error_len().is_some() {
                    self.failed = true;
                    return false;
                }
                let tail = &chunk[e.valid_up_to()..];
                if tail.len() >= 4 {
                    self.failed = true;
                    return false;
                }
                self.pending[..tail.len()].copy_from_slice(tail);
                self.len = tail.len() as u8;
                true
            }
        }
    }

    /// Finishes the stream, returning `true` iff no truncated trailing sequence or error occurred.
    #[inline]
    #[must_use]
    pub(in crate::core) const fn finish(self) -> bool {
        !self.failed && self.len == 0
    }
}

/// Encodes Unicode scalar value `cp` into `dst`, returning `None` for surrogates or `> 0x10FFFF`.
#[inline]
#[must_use]
pub(in crate::core) fn encode_codepoint(cp: u32, dst: &mut [u8; 4]) -> Option<&[u8]> {
    Some(char::from_u32(cp)?.encode_utf8(dst).as_bytes())
}

/// Combines a UTF-16 high surrogate (`0xD800..=0xDBFF`) and low surrogate (`0xDC00..=0xDFFF`).
#[inline]
#[must_use]
pub(in crate::core) const fn combine_surrogates(hi: u16, lo: u16) -> Option<u32> {
    if hi >= 0xD800 && hi <= 0xDBFF && lo >= 0xDC00 && lo <= 0xDFFF {
        Some(0x1_0000 + (((hi as u32 - 0xD800) << 10) | (lo as u32 - 0xDC00)))
    } else {
        None
    }
}

#[inline]
const fn hex_nibble(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

/// Parses 2 ASCII hex digits into `u8`, returning `Err(bad_index)` on non-hex byte.
#[inline]
pub(in crate::core) const fn parse_hex_u8(b: &[u8; 2]) -> core::result::Result<u8, usize> {
    let Some(h0) = hex_nibble(b[0]) else {
        return Err(0);
    };
    let Some(h1) = hex_nibble(b[1]) else {
        return Err(1);
    };
    Ok((h0 << 4) | h1)
}

/// Parses 4 ASCII hex digits into `u16`, returning `Err(bad_index)` on non-hex byte.
#[inline]
pub(in crate::core) const fn parse_hex_u16(b: &[u8; 4]) -> core::result::Result<u16, usize> {
    let mut acc = 0_u16;
    let mut i = 0_usize;
    while i < 4 {
        let Some(n) = hex_nibble(b[i]) else {
            return Err(i);
        };
        acc = (acc << 4) | (n as u16);
        i += 1;
    }
    Ok(acc)
}

/// Parses 8 ASCII hex digits into `u32`, returning `Err(bad_index)` on non-hex byte.
#[inline]
pub(in crate::core) const fn parse_hex_u32(b: &[u8; 8]) -> core::result::Result<u32, usize> {
    let mut acc = 0_u32;
    let mut i = 0_usize;
    while i < 8 {
        let Some(n) = hex_nibble(b[i]) else {
            return Err(i);
        };
        acc = (acc << 4) | (n as u32);
        i += 1;
    }
    Ok(acc)
}

/// Decodes two ASCII hex digits at `bytes[..2]` with exact error offsets.
#[inline]
pub(in crate::core) fn decode_hex2_at(bytes: &[u8], err_off: usize) -> Result<u8> {
    let Ok(arr) = <&[u8; 2]>::try_from(bytes.get(..2).unwrap_or(&[])) else {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            err_off,
            "truncated 2-digit hex escape",
        ));
    };
    parse_hex_u8(arr).map_err(|i| {
        Error::new(
            ErrorCode::InvalidEscape,
            err_off + i,
            "invalid hex digit in 2-digit escape",
        )
    })
}

/// Decodes four ASCII hex digits at `bytes[..4]` with exact error offsets.
#[inline]
pub(in crate::core) fn decode_hex4_at(bytes: &[u8], err_off: usize) -> Result<u16> {
    let Ok(arr) = <&[u8; 4]>::try_from(bytes.get(..4).unwrap_or(&[])) else {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            err_off,
            "truncated 4-digit hex escape",
        ));
    };
    parse_hex_u16(arr).map_err(|i| {
        Error::new(
            ErrorCode::InvalidEscape,
            err_off + i,
            "invalid hex digit in 4-digit escape",
        )
    })
}

/// Decodes a UTF-16 `\uXXXX` unit (and mandatory `\uDC00..\uDFFF` pair for high surrogates)
/// immediately after `\u`, writing UTF-8 into `utf8_buf` and returning `(encoded, consumed)`.
pub(in crate::core) fn decode_utf16_pair_at<'buf>(
    after_u: &[u8],
    after_u_off: usize,
    esc_backslash_off: usize,
    utf8_buf: &'buf mut [u8; 4],
) -> Result<(&'buf [u8], usize)> {
    let u1 = decode_hex4_at(after_u, after_u_off)?;
    let (cp, consumed) = if (0xD800..=0xDBFF).contains(&u1) {
        if after_u.len() < 10 || after_u[4] != b'\\' || after_u[5] != b'u' {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                esc_backslash_off,
                "unpaired high UTF-16 surrogate in \\uXXXX escape",
            ));
        }
        let u2 = decode_hex4_at(&after_u[6..], after_u_off + 6)?;
        let Some(paired) = combine_surrogates(u1, u2) else {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                after_u_off + 4,
                "invalid low UTF-16 surrogate in \\uXXXX escape",
            ));
        };
        (paired, 10)
    } else if (0xDC00..=0xDFFF).contains(&u1) {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            esc_backslash_off,
            "lone low UTF-16 surrogate in \\uXXXX escape",
        ));
    } else {
        (u32::from(u1), 4)
    };
    let Some(enc) = encode_codepoint(cp, utf8_buf) else {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            esc_backslash_off,
            "invalid Unicode scalar value",
        ));
    };
    Ok((enc, consumed))
}

/// Decodes `2`, `4`, or `8` hex digits into a strict Unicode scalar value (`!surrogate && <= 0x10FFFF`).
pub(in crate::core) fn decode_scalar_hex_at<'buf>(
    bytes: &[u8],
    digits: usize,
    digits_off: usize,
    esc_off: usize,
    utf8_buf: &'buf mut [u8; 4],
) -> Result<&'buf [u8]> {
    if bytes.len() < digits {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            digits_off,
            "truncated Unicode hex escape",
        ));
    }
    let cp = match digits {
        2 => u32::from(decode_hex2_at(bytes, digits_off)?),
        4 => u32::from(decode_hex4_at(bytes, digits_off)?),
        8 => {
            let arr: &[u8; 8] = bytes[..8].try_into().expect("checked 8-byte slice");
            parse_hex_u32(arr).map_err(|i| {
                Error::new(
                    ErrorCode::InvalidEscape,
                    digits_off + i,
                    "invalid hex digit in Unicode escape",
                )
            })?
        }
        _ => {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                esc_off,
                "unsupported hex digit width",
            ));
        }
    };
    encode_codepoint(cp, utf8_buf).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidEscape,
            esc_off,
            "escape is not a valid Unicode scalar value",
        )
    })
}

#[cfg(test)]
mod tests {
    use super::{Utf8Stream, combine_surrogates, parse_hex_u16, parse_hex_u32, strip_bom};

    #[test]
    fn streaming_utf8_handles_split_multibyte_sequences_and_rejects_invalid() {
        let sample = "Hello 世界 🚀 — Café".as_bytes();
        for step in 1..=7 {
            let mut s = Utf8Stream::new();
            for chunk in sample.chunks(step) {
                assert!(s.push(chunk));
            }
            assert!(s.finish());
        }
        let mut trunc = Utf8Stream::new();
        assert!(trunc.push(&[0xF0, 0x9F]));
        assert!(!trunc.finish());

        let mut bad = Utf8Stream::new();
        assert!(!bad.push(&[0xED, 0xA0, 0x80]));

        assert_eq!(strip_bom(b"\xEF\xBB\xBFabc"), (&b"abc"[..], 3));
        assert_eq!(combine_surrogates(0xD83D, 0xDE80), Some(0x1F680));
        assert_eq!(parse_hex_u16(b"1a2F"), Ok(0x1A2F));
        assert_eq!(parse_hex_u32(b"0001F680"), Ok(0x1F680));
    }
}
