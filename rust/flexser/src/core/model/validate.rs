// SPDX-License-Identifier: MIT

//! Zero-heap (up to 256 levels for `KeyOrder::Source`) [`ValueSink`] structural & UTF-8 validator.

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::tape::NodeKind;
use crate::core::model::{
    KeyOrder, ParsedNum, PathAction, PathPolicy, PathSeg, PathStream, RawNumSpan, TemporalVal,
    TextChunks, ValueSink, WireSpan,
};

/// Maximum stack frame capacity of [`Validator`] without heap allocation.
pub const MAX_VALIDATOR_STACK: usize = 256;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) enum ContainerKind {
    Map(KeyOrder),
    Seq,
    Elem,
}

#[derive(Clone, Copy)]
struct ValFrame {
    kind: ContainerKind,
    expect_key: bool,
    lex_base: usize,
    has_prev_key: bool,
}

#[inline]
pub(super) fn syntax_err(off: usize, msg: &'static str) -> Error {
    Error::new(ErrorCode::InvalidSyntax, off, msg)
}

/// Zero-heap (for `KeyOrder::Source` up to 256 nesting levels) [`ValueSink`] structural validator.
pub struct Validator {
    frames: [ValFrame; MAX_VALIDATOR_STACK],
    depth: usize,
    max_depth: usize,
    root_values: usize,
    active_tag: u8,
    lex_keys: Vec<u8>,
}

impl Validator {
    /// Creates a structural [`Validator`] enforcing `max_depth` (`<= 256`).
    #[inline]
    #[must_use]
    pub fn new(max_depth: usize) -> Self {
        let dummy = ValFrame {
            kind: ContainerKind::Seq,
            expect_key: false,
            lex_base: 0,
            has_prev_key: false,
        };
        Self {
            frames: [dummy; MAX_VALIDATOR_STACK],
            depth: 0,
            max_depth: max_depth.min(MAX_VALIDATOR_STACK),
            root_values: 0,
            active_tag: 0,
            lex_keys: Vec::new(),
        }
    }

    /// Number of complete top-level values observed.
    #[inline]
    #[must_use]
    pub const fn root_values(&self) -> usize {
        self.root_values
    }

    /// Verifies that all opened containers were closed cleanly at end-of-input.
    pub fn finish(&self, eof_off: usize) -> Result<()> {
        if self.depth != 0 {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                eof_off,
                "unclosed container at end of input",
            ));
        }
        Ok(())
    }

    #[inline]
    fn scalar(&mut self, off: usize) -> Result<()> {
        self.before_value(off)?;
        if self.depth == 0 {
            self.root_values += 1;
        }
        Ok(())
    }

    #[inline]
    fn before_value(&mut self, off: usize) -> Result<()> {
        if self.depth > 0 {
            let f = &mut self.frames[self.depth - 1];
            if matches!(f.kind, ContainerKind::Map(_)) {
                if f.expect_key {
                    return Err(syntax_err(off, "expected map key before map value"));
                }
                f.expect_key = true;
            }
        }
        Ok(())
    }

    fn check_key_bytes(&mut self, key: &[u8], off: usize) -> Result<()> {
        if self.depth == 0 {
            return Err(syntax_err(off, "map key outside map container"));
        }
        let f = &mut self.frames[self.depth - 1];
        let ContainerKind::Map(order) = f.kind else {
            return Err(syntax_err(off, "map key inside non-map container"));
        };
        if !f.expect_key {
            return Err(syntax_err(off, "duplicate map key without value"));
        }
        if order == KeyOrder::LexBytes {
            if f.has_prev_key && &self.lex_keys[f.lex_base..] >= key {
                return Err(syntax_err(
                    off,
                    "map keys are not in strict lexicographic byte order",
                ));
            }
            self.lex_keys.truncate(f.lex_base);
            self.lex_keys.extend_from_slice(key);
            f.has_prev_key = true;
        }
        f.expect_key = false;
        Ok(())
    }

    fn push_frame(&mut self, kind: ContainerKind, off: usize) -> Result<()> {
        if self.depth >= self.max_depth {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                off,
                "container nesting exceeds max_depth",
            ));
        }
        self.before_value(off)?;
        self.frames[self.depth] = ValFrame {
            kind,
            expect_key: matches!(kind, ContainerKind::Map(_)),
            lex_base: self.lex_keys.len(),
            has_prev_key: false,
        };
        self.depth += 1;
        Ok(())
    }

    fn pop_frame(&mut self, expected: fn(ContainerKind) -> bool, off: usize) -> Result<()> {
        if self.depth == 0 {
            return Err(syntax_err(off, "closing unopened container"));
        }
        let top = self.frames[self.depth - 1];
        if !expected(top.kind) {
            return Err(syntax_err(off, "mismatched container closing delimiter"));
        }
        if matches!(top.kind, ContainerKind::Map(_)) && !top.expect_key {
            return Err(syntax_err(
                off,
                "dangling map key without value before map close",
            ));
        }
        self.lex_keys.truncate(top.lex_base);
        self.depth -= 1;
        if self.depth == 0 {
            self.root_values += 1;
        }
        Ok(())
    }
}

impl<'a> ValueSink<'a> for Validator {
    #[inline]
    fn null(&mut self, off: usize) -> Result<()> {
        self.scalar(off)
    }

    #[inline]
    fn bool_val(&mut self, _v: bool, off: usize) -> Result<()> {
        self.scalar(off)
    }

    #[inline]
    fn number_raw(&mut self, span: RawNumSpan<'a>) -> Result<()> {
        self.scalar(span.offset as usize)
    }

    #[inline]
    fn number_val(&mut self, _val: ParsedNum, off: usize) -> Result<()> {
        self.scalar(off)
    }

    #[inline]
    fn str_wire(&mut self, s: WireSpan<'a>) -> Result<()> {
        self.scalar(s.offset as usize)
    }

    fn str_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()> {
        chunks.drain_and_validate()?;
        self.scalar(off)
    }

    #[inline]
    fn bytes_wire(&mut self, b: WireSpan<'a>) -> Result<()> {
        self.scalar(b.offset as usize)
    }

    #[inline]
    fn temporal(&mut self, _t: TemporalVal, _raw: Option<WireSpan<'a>>, off: usize) -> Result<()> {
        self.scalar(off)
    }

    #[inline]
    fn begin_map(&mut self, _len_hint: Option<usize>, order: KeyOrder, off: usize) -> Result<()> {
        self.push_frame(ContainerKind::Map(order), off)
    }

    #[inline]
    fn key_wire(&mut self, k: WireSpan<'a>) -> Result<()> {
        self.check_key_bytes(k.bytes, k.offset as usize)
    }

    fn key_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()> {
        if self.depth > 0
            && matches!(
                self.frames[self.depth - 1].kind,
                ContainerKind::Map(KeyOrder::LexBytes)
            )
        {
            let mut key_buf = Vec::new();
            chunks.drive(&mut |piece| {
                key_buf.extend_from_slice(piece);
                Ok(())
            })?;
            return self.check_key_bytes(&key_buf, off);
        }
        chunks.drain_and_validate()?;
        self.check_key_bytes(&[], off)
    }

    #[inline]
    fn end_map(&mut self, off: usize) -> Result<()> {
        self.pop_frame(|k| matches!(k, ContainerKind::Map(_)), off)
    }

    #[inline]
    fn begin_seq(&mut self, _len_hint: Option<usize>, off: usize) -> Result<()> {
        self.push_frame(ContainerKind::Seq, off)
    }

    #[inline]
    fn end_seq(&mut self, off: usize) -> Result<()> {
        self.pop_frame(|k| k == ContainerKind::Seq, off)
    }

    #[inline]
    fn begin_elem(&mut self, tag: WireSpan<'a>) -> Result<()> {
        self.push_frame(ContainerKind::Elem, tag.offset as usize)
    }

    #[inline]
    fn attr_wire(&mut self, k: WireSpan<'a>, _v: WireSpan<'a>) -> Result<()> {
        if self.depth == 0 || self.frames[self.depth - 1].kind != ContainerKind::Elem {
            return Err(syntax_err(
                k.offset as usize,
                "attribute outside element container",
            ));
        }
        Ok(())
    }

    fn attr_chunks(&mut self, k: WireSpan<'a>, v: &mut dyn TextChunks, _off: usize) -> Result<()> {
        self.attr_wire(k, k)?;
        v.drain_and_validate()
    }

    #[inline]
    fn leaf_wire(&mut self, _kind: NodeKind, body: WireSpan<'a>) -> Result<()> {
        self.scalar(body.offset as usize)
    }

    fn leaf_chunks(
        &mut self,
        _kind: NodeKind,
        body: &mut dyn TextChunks,
        off: usize,
    ) -> Result<()> {
        body.drain_and_validate()?;
        self.scalar(off)
    }

    #[inline]
    fn pi_wire(&mut self, target: WireSpan<'a>, _data: WireSpan<'a>) -> Result<()> {
        self.scalar(target.offset as usize)
    }

    #[inline]
    fn end_elem(&mut self, off: usize) -> Result<()> {
        self.pop_frame(|k| k == ContainerKind::Elem, off)
    }

    fn select_path(
        &mut self,
        op: u8,
        path: &mut dyn PathStream<'a>,
        policy: &dyn PathPolicy,
        off: usize,
    ) -> Result<()> {
        let mut saw_any = false;
        while let Some((seg, is_last, seg_off)) = path.next_seg()? {
            saw_any = true;
            if let PathSeg::Chunks(c) = seg {
                c.drain_and_validate()?;
            }
            if is_last {
                let (PathAction::EnterMap { new_tag } | PathAction::AppendArrayMap { new_tag }) =
                    policy.step(self.active_tag, op, seg_off)?;
                self.active_tag = new_tag;
            }
        }
        if !saw_any {
            return Err(syntax_err(off, "empty section path"));
        }
        Ok(())
    }
}
