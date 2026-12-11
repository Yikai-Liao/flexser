// SPDX-License-Identifier: MIT

//! Zero-overhead error contract synchronized with C++ `flexser::ErrorCode` (`core/result.hpp`).

use std::fmt;

/// Deterministic failure classifications shared across all Flexser language implementations.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ErrorCode {
    /// No error.
    Ok = 0,
    /// Invalid RFC 3629 UTF-8 sequence.
    InvalidUtf8 = 1,
    /// Unexpected end of input buffer.
    UnexpectedEof = 2,
    /// Lexical or structural grammar violation.
    InvalidSyntax = 3,
    /// Closing XML tag does not match the open element.
    MismatchedClosingTag = 4,
    /// Open XML tag never closed before EOF.
    UnclosedTag = 5,
    /// String literal missing closing quote.
    UnclosedQuote = 6,
    /// XML comment missing closing `-->`.
    UnclosedComment = 7,
    /// XML CDATA section missing closing `]]>`.
    UnclosedCData = 8,
    /// Malformed escape sequence, entity reference, or lone UTF-16 surrogate.
    InvalidEscape = 9,
    /// Borrowed zero-copy view requested on an escaped or unretained temporary input.
    UnbufferedEscapeInView = 10,
    /// Malformed or overflowing numeric token.
    InvalidNumber = 11,
    /// Container nesting exceeded `max_depth`.
    DepthLimitExceeded = 12,
    /// Input exceeds 32-bit `TapeNode` byte-offset addressable range.
    InputTooLarge = 13,
    /// Required typed field missing from object.
    MissingRequiredField = 14,
    /// Wire value kind incompatible with target Rust type or Arrow schema.
    TypeMismatch = 15,
    /// Invalid XPath query expression.
    InvalidXPath = 16,
}

impl ErrorCode {
    /// Canonical diagnostic identifier matching C++ `flexser::error_code_name`.
    #[inline]
    pub const fn name(self) -> &'static str {
        match self {
            Self::Ok => "Ok",
            Self::InvalidUtf8 => "InvalidUtf8",
            Self::UnexpectedEof => "UnexpectedEof",
            Self::InvalidSyntax => "InvalidSyntax",
            Self::MismatchedClosingTag => "MismatchedClosingTag",
            Self::UnclosedTag => "UnclosedTag",
            Self::UnclosedQuote => "UnclosedQuote",
            Self::UnclosedComment => "UnclosedComment",
            Self::UnclosedCData => "UnclosedCData",
            Self::InvalidEscape => "InvalidEscape",
            Self::UnbufferedEscapeInView => "UnbufferedEscapeInView",
            Self::InvalidNumber => "InvalidNumber",
            Self::DepthLimitExceeded => "DepthLimitExceeded",
            Self::InputTooLarge => "InputTooLarge",
            Self::MissingRequiredField => "MissingRequiredField",
            Self::TypeMismatch => "TypeMismatch",
            Self::InvalidXPath => "InvalidXPath",
        }
    }
}

/// Compact parse, validation, or FFI import failure carrying its exact byte offset.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Error {
    /// Classification code.
    pub code: ErrorCode,
    /// Zero-based byte offset in the input stream where the error occurred.
    pub offset: usize,
    /// Static human-readable diagnostic message.
    pub msg: &'static str,
}

impl Error {
    /// Constructs an [`Error`] at `offset` with static message `msg`.
    #[inline]
    pub const fn new(code: ErrorCode, offset: usize, msg: &'static str) -> Self {
        Self { code, offset, msg }
    }

    /// Resolves 1-based `(line, column)` on cold diagnostic paths without slowing hot parsing.
    pub fn locate_line_col(&self, input: &[u8]) -> (usize, usize) {
        let end = self.offset.min(input.len());
        let mut line = 1usize;
        let mut line_start = 0usize;
        for (i, &b) in input[..end].iter().enumerate() {
            if b == b'\n' {
                line += 1;
                line_start = i + 1;
            }
        }
        (line, (end - line_start) + 1)
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} @{} {}", self.code.name(), self.offset, self.msg)
    }
}

impl std::error::Error for Error {}

/// Convenience result alias used across `flexser`.
pub type Result<T> = std::result::Result<T, Error>;
