// SPDX-License-Identifier: MIT

//! Unified error model synchronized with C++ `core/result.hpp` and `conformance/semantics.md`.

use std::fmt;

/// Canonical error classification across Flexser text, binary, columnar, and region dialects.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ErrorCode {
    /// Unexpected end of input before construct closed.
    UnexpectedEof,
    /// Syntax error (unexpected token, missing delimiter, or invalid tag).
    InvalidSyntax,
    /// Invalid RFC 3629 UTF-8 byte sequence or lone surrogate escape.
    InvalidUtf8,
    /// Invalid string escape or unescaped control byte (`0x00..=0x1F`).
    InvalidEscape,
    /// Integer or floating-point literal overflow or malformed digits.
    InvalidNumber,
    /// Trailing non-whitespace bytes after root value.
    TrailingBytes,
    /// Nesting depth exceeded configured bound.
    DepthLimitExceeded,
    /// Borrowed view requested on an escaped string (`conformance/semantics.md`).
    UnbufferedEscapeInView,
    /// Malformed or truncated binary columnar frame.
    InvalidColumnarFrame,
    /// Duplicate key within a strict mapping/section scope (`ScopeKeyGuard`).
    DuplicateKey,
    /// Malformed binary chunk, header magic, or bit reservoir frame.
    InvalidBinaryFrame,
    /// CRC-32, Adler-32, or frame integrity mismatch.
    ChecksumMismatch,
    /// Out-of-bounds, misaligned, or unmapped pointer in a compacted object region.
    InvalidRegionPointer,
    /// Cycle detected while traversing a compacted region DAG.
    CyclicRegionGraph,
}

/// Parse or decode failure carrying [`ErrorCode`] and byte `offset`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Error {
    /// Error category.
    pub code: ErrorCode,
    /// Byte offset in the input stream where failure was detected.
    pub offset: usize,
}

impl Error {
    /// Constructs a new [`Error`] at `offset`.
    #[inline(always)]
    pub const fn new(code: ErrorCode, offset: usize) -> Self {
        Self { code, offset }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{:?} at byte {}", self.code, self.offset)
    }
}

impl std::error::Error for Error {}

/// Result alias for Flexser operations.
pub type Result<T> = std::result::Result<T, Error>;
