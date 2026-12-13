// SPDX-License-Identifier: MIT

//! Domain-blind doubled-delimiter field descriptors and streaming [`TextChunks`] unescapers
//! (`[u8; 128]` stack coalescing + RFC 3629 [`Utf8Stream`] validation).

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::{TextChunks, WireSpan};
use crate::core::prim::scan::{ByteSet, Lut16, find_in_set};
use crate::core::prim::utf8::Utf8Stream;

pub(super) const DQUOTE_LUT: Lut16 = Lut16::from_set(ByteSet::byte(0x22));
pub(super) const SQUOTE_LUT: Lut16 = Lut16::from_set(ByteSet::byte(b'\''));

#[inline(always)]
pub(super) fn find_quote_rel(hay: &[u8], quote: u8) -> usize {
    match quote {
        0x22 => find_in_set(hay, &DQUOTE_LUT),
        b'\'' => find_in_set(hay, &SQUOTE_LUT),
        _ => hay.iter().position(|&b| b == quote).unwrap_or(hay.len()),
    }
}

/// Scanned field distinguishing zero-copy clean slices from doubled-delimiter (`""` / `''`) escapes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DoubledQuoted<'a> {
    /// Unescaped UTF-8 slice borrowed directly from the input buffer.
    Clean(WireSpan<'a>),
    /// Inner slice between outer quote bytes containing one or more doubled `quote` pairs.
    Escaped {
        /// Raw inner byte span strictly inside the enclosing delimiter pair.
        inner: WireSpan<'a>,
        /// Repeated ASCII delimiter byte (`0x22` or `b'\''`).
        quote: u8,
    },
}

/// Streaming [`TextChunks`] unescaper collapsing doubled `quote` byte pairs on a `[u8; 128]` stack buffer.
pub struct DoubledDelimChunks<'a> {
    inner: WireSpan<'a>,
    quote: u8,
    cursor: usize,
    done: bool,
}

impl<'a> DoubledDelimChunks<'a> {
    /// Creates a streaming unescaper over `inner` for doubled ASCII `quote` pairs.
    #[inline]
    #[must_use]
    pub const fn new(inner: WireSpan<'a>, quote: u8) -> Self {
        Self {
            inner,
            quote,
            cursor: 0,
            done: false,
        }
    }
}

impl TextChunks for DoubledDelimChunks<'_> {
    fn drive(&mut self, emit: &mut dyn FnMut(&[u8]) -> Result<()>) -> Result<()> {
        if self.done {
            return Ok(());
        }
        self.done = true;
        debug_assert!(self.quote.is_ascii());
        let bytes = self.inner.bytes;
        let base = self.inner.offset as usize;
        let mut utf8 = Utf8Stream::new();
        let mut stack = [0_u8; 128];
        let mut used = 0_usize;

        while self.cursor < bytes.len() {
            let rel = find_quote_rel(&bytes[self.cursor..], self.quote);
            let q = self.cursor + rel;
            let (piece, piece_off, next_cursor) = if q >= bytes.len() {
                (&bytes[self.cursor..], base + self.cursor, bytes.len())
            } else if q + 1 < bytes.len() && bytes[q + 1] == self.quote {
                (&bytes[self.cursor..q + 1], base + self.cursor, q + 2)
            } else {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    base + q,
                    "unpaired delimiter inside doubled-delimiter text",
                ));
            };
            self.cursor = next_cursor;
            if !utf8.push(piece) {
                let err_off = std::str::from_utf8(piece)
                    .err()
                    .map_or(piece_off, |e| piece_off + e.valid_up_to());
                return Err(Error::new(
                    ErrorCode::InvalidUtf8,
                    err_off,
                    "invalid UTF-8 in doubled-delimiter text",
                ));
            }
            if piece.len() <= stack.len() - used {
                stack[used..used + piece.len()].copy_from_slice(piece);
                used += piece.len();
            } else {
                if used > 0 {
                    emit(&stack[..used])?;
                    used = 0;
                }
                if piece.len() <= stack.len() {
                    stack[..piece.len()].copy_from_slice(piece);
                    used = piece.len();
                } else {
                    emit(piece)?;
                }
            }
        }
        if !utf8.finish() {
            return Err(Error::new(
                ErrorCode::InvalidUtf8,
                base + bytes.len(),
                "truncated UTF-8 at end of doubled-delimiter text",
            ));
        }
        if used > 0 {
            emit(&stack[..used])?;
        }
        Ok(())
    }

    #[inline]
    fn is_done(&self) -> bool {
        self.done
    }
}
