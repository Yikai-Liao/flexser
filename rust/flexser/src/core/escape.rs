// SPDX-License-Identifier: MIT

//! Single core authority for 4-hex-digit nibble parsing and UTF-16 `\uXXXX` surrogate-pair
//! decoding shared across JSON/brace and line/configuration engines.

use crate::core::error::{Error, ErrorCode, Result};

/// Decodes two ASCII hexadecimal digits at `bytes[..2]` into a `u8`, reporting exact byte offsets.
#[inline]
pub(crate) fn decode_hex2_u8(bytes: &[u8], err_off: usize) -> Result<u8> {
    if bytes.len() < 2 {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            err_off,
            "truncated \\xXX hex escape",
        ));
    }
    let mut acc = 0u8;
    for (i, &b) in bytes[..2].iter().enumerate() {
        let nib = match b {
            b'0'..=b'9' => b - b'0',
            b'a'..=b'f' => b - b'a' + 10,
            b'A'..=b'F' => b - b'A' + 10,
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    err_off + i,
                    "invalid hex digit in \\xXX escape",
                ));
            }
        };
        acc = (acc << 4) | nib;
    }
    Ok(acc)
}

/// Decodes four ASCII hexadecimal digits at `bytes[..4]` into a `u16`, reporting exact byte offsets.
#[inline]
pub(crate) fn decode_hex4_u16(bytes: &[u8], err_off: usize) -> Result<u16> {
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

/// Decodes a `\uXXXX` escape (and mandatory trailing `\uDC00..\uDFFF` low surrogate when the
/// first unit is a high surrogate) starting immediately after `\u`.
///
/// Returns `(encoded_utf8_bytes, bytes_consumed_after_first_u)`.
pub(crate) fn decode_utf16_escape<'buf>(
    after_u: &[u8],
    after_u_off: usize,
    esc_backslash_off: usize,
    utf8_buf: &'buf mut [u8; 4],
) -> Result<(&'buf [u8], usize)> {
    let u1 = decode_hex4_u16(after_u, after_u_off)?;
    let mut consumed = 4usize;
    let cp: u32 = if (0xD800..=0xDBFF).contains(&u1) {
        if after_u.len() < 10 || after_u[4] != b'\\' || after_u[5] != b'u' {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                esc_backslash_off,
                "unpaired high UTF-16 surrogate in \\uXXXX escape",
            ));
        }
        let u2 = decode_hex4_u16(&after_u[6..], after_u_off + 6)?;
        if !(0xDC00..=0xDFFF).contains(&u2) {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                after_u_off + 4,
                "invalid low UTF-16 surrogate in \\uXXXX escape",
            ));
        }
        consumed = 10;
        0x1_0000 + (((u1 as u32 - 0xD800) << 10) | (u2 as u32 - 0xDC00))
    } else if (0xDC00..=0xDFFF).contains(&u1) {
        return Err(Error::new(
            ErrorCode::InvalidEscape,
            esc_backslash_off,
            "lone low UTF-16 surrogate in \\uXXXX escape",
        ));
    } else {
        u1 as u32
    };
    let ch = char::from_u32(cp).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidEscape,
            esc_backslash_off,
            "invalid Unicode scalar value in \\uXXXX escape",
        )
    })?;
    Ok((ch.encode_utf8(utf8_buf).as_bytes(), consumed))
}

/// Decodes `digits` (`2`, `4`, or `8`) hexadecimal digits into a strict Unicode scalar value
/// (rejecting UTF-16 surrogates `U+D800..=U+DFFF` and code points above `U+10FFFF`, as required
/// by TOML v1.0.0 and YAML 1.2.2) and encodes it as UTF-8 into `utf8_buf`.
pub(crate) fn decode_unicode_scalar_hex<'buf>(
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
    let mut cp = 0u32;
    for (i, &b) in bytes[..digits].iter().enumerate() {
        let nib = match b {
            b'0'..=b'9' => (b - b'0') as u32,
            b'a'..=b'f' => (b - b'a' + 10) as u32,
            b'A'..=b'F' => (b - b'A' + 10) as u32,
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    digits_off + i,
                    "invalid hex digit in Unicode escape",
                ));
            }
        };
        cp = (cp << 4) | nib;
    }
    let ch = char::from_u32(cp).ok_or_else(|| {
        Error::new(
            ErrorCode::InvalidEscape,
            esc_off,
            "escape is not a valid Unicode scalar value",
        )
    })?;
    Ok(ch.encode_utf8(utf8_buf).as_bytes())
}
