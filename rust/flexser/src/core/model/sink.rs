// SPDX-License-Identifier: MIT

//! Zero-copy [`Document<'a>`] tape builder ([`DocBuilder`]) and reusable `'static` L1 record
//! transcoding slab ([`TapeSlab`]) implementing [`ValueSink`].

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::model::cursor::DocCursor;
use crate::core::model::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode};
use crate::core::model::validate::{ContainerKind, syntax_err};
use crate::core::model::{
    KeyOrder, ParsedNum, PathAction, PathPolicy, PathSeg, PathStream, RawNumSpan, TemporalVal,
    TextChunks, ValueSink, WalkOrder, WireSpan,
};
use crate::core::prim::num::{format_i64, format_u64};

#[derive(Clone, Copy)]
struct OpenContainer {
    node_idx: u32,
    kind: ContainerKind,
    expect_key: bool,
    lex_base: usize,
    has_prev_key: bool,
    synthetic_path: bool,
}

#[derive(Clone, Copy)]
struct PendingElem {
    tag: RawSpan,
    arena_off: u32,
    attr_count: u32,
}

/// Zero-copy [`ValueSink`] building a [`Document<'a>`] (`borrows_input = true`) or populating a
/// `'static` [`TapeSlab`] (`borrows_input = false`).
pub struct DocBuilder<'d, 'a> {
    doc: &'d mut Document<'a>,
    borrows_input: bool,
    max_depth: usize,
    stack: Vec<OpenContainer>,
    pending_key: RawSpan,
    pending_elem: Option<PendingElem>,
    node_tags: Vec<(u32, u8)>,
    lex_keys: Vec<u8>,
}

impl<'d, 'a> DocBuilder<'d, 'a> {
    /// Resets `doc` for `raw` in `fmt` and returns a zero-copy [`DocBuilder`].
    #[must_use]
    pub fn new(doc: &'d mut Document<'a>, raw: &'a [u8], fmt: Format, max_depth: usize) -> Self {
        doc.reset_for_input(raw, fmt, (raw.len() / 8) + 8);
        Self::with_mode(doc, true, max_depth)
    }

    fn new_slab(doc: &'d mut Document<'a>, fmt: Format, max_depth: usize) -> Self {
        doc.reset_for_input(&[], fmt, 16);
        Self::with_mode(doc, false, max_depth)
    }

    #[inline]
    fn with_mode(doc: &'d mut Document<'a>, borrows_input: bool, max_depth: usize) -> Self {
        Self {
            doc,
            borrows_input,
            max_depth,
            stack: Vec::with_capacity(16),
            pending_key: RawSpan::default(),
            pending_elem: None,
            node_tags: Vec::new(),
            lex_keys: Vec::new(),
        }
    }

    /// Closes any synthetic section-path containers opened by [`Self::select_path`] and verifies
    /// zero unclosed explicit containers remain.
    pub fn finish(mut self, eof_off: usize) -> Result<()> {
        if self.pending_elem.is_some() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                eof_off,
                "unclosed element header at end of input",
            ));
        }
        while self.stack.last().is_some_and(|c| c.synthetic_path) {
            let top = self.stack.pop().expect("checked non-empty");
            self.doc.close_container(top.node_idx);
        }
        if !self.stack.is_empty() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                eof_off,
                "unclosed container at end of input",
            ));
        }
        Ok(())
    }

    #[inline]
    fn push_open(&mut self, node_idx: u32, kind: ContainerKind, synthetic_path: bool) {
        self.stack.push(OpenContainer {
            node_idx,
            kind,
            expect_key: matches!(kind, ContainerKind::Map(_)),
            lex_base: self.lex_keys.len(),
            has_prev_key: false,
            synthetic_path,
        });
    }

    #[inline]
    fn pop_open(&mut self, expected: fn(ContainerKind) -> bool, off: usize) -> Result<()> {
        let Some(top) = self.stack.pop() else {
            return Err(syntax_err(off, "closing unopened container"));
        };
        if !expected(top.kind) {
            return Err(syntax_err(off, "mismatched container closing delimiter"));
        }
        if matches!(top.kind, ContainerKind::Map(_)) && !top.expect_key {
            return Err(syntax_err(
                off,
                "dangling map key without value before map close",
            ));
        }
        if !self.lex_keys.is_empty() {
            self.lex_keys.truncate(top.lex_base);
        }
        self.doc.close_container(top.node_idx);
        Ok(())
    }

    #[inline(always)]
    fn materialize_wire(&mut self, span: WireSpan<'_>) -> RawSpan {
        if self.borrows_input {
            RawSpan {
                off: span.offset,
                len: span.bytes.len() as u32,
                in_arena: false,
            }
        } else {
            self.doc.append_arena(span.bytes)
        }
    }

    fn materialize_chunks(&mut self, chunks: &mut dyn TextChunks) -> Result<RawSpan> {
        let start = self.doc.arena_slice().len();
        let arena = self.doc.arena_mut();
        if let Err(e) = chunks.drive(&mut |piece| {
            arena.extend_from_slice(piece);
            Ok(())
        }) {
            self.doc.arena_mut().truncate(start);
            return Err(e);
        }
        Ok(RawSpan {
            off: start as u32,
            len: (self.doc.arena_slice().len() - start) as u32,
            in_arena: true,
        })
    }

    #[inline(always)]
    fn flush_pending_elem(&mut self, off: usize) -> Result<()> {
        if self.pending_elem.is_some() {
            self.finish_pending_elem(off)?;
        }
        Ok(())
    }

    #[cold]
    fn finish_pending_elem(&mut self, off: usize) -> Result<()> {
        let Some(pe) = self.pending_elem.take() else {
            return Ok(());
        };
        if self.stack.len() >= self.max_depth {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                off,
                "element nesting exceeds max_depth",
            ));
        }
        let has_attrs = pe.attr_count > 0;
        if has_attrs {
            let at = pe.arena_off as usize;
            self.doc.arena_mut()[at..at + 4].copy_from_slice(&pe.attr_count.to_le_bytes());
        }
        let parent = self.stack.last().map_or(TapeNode::NULL_IDX, |c| c.node_idx);
        let idx = self.doc.push_container(
            NodeKind::Element,
            parent,
            pe.tag,
            has_attrs,
            if has_attrs { pe.arena_off } else { 0 },
            has_attrs,
        );
        self.push_open(idx, ContainerKind::Elem, false);
        Ok(())
    }

    #[inline(always)]
    fn take_parent_and_key(&mut self, off: usize) -> Result<(u32, RawSpan)> {
        self.flush_pending_elem(off)?;
        let Some(top) = self.stack.last_mut() else {
            return Ok((TapeNode::NULL_IDX, RawSpan::default()));
        };
        if matches!(top.kind, ContainerKind::Map(_)) {
            if top.expect_key {
                return Err(syntax_err(off, "expected map key before map value"));
            }
            top.expect_key = true;
            Ok((top.node_idx, core::mem::take(&mut self.pending_key)))
        } else {
            Ok((top.node_idx, RawSpan::default()))
        }
    }

    #[inline(always)]
    fn accept_key(&mut self, key_span: RawSpan, direct: Option<&[u8]>, off: usize) -> Result<()> {
        self.flush_pending_elem(off)?;
        let Some(top) = self.stack.last_mut() else {
            return Err(syntax_err(off, "map key outside map container"));
        };
        let ContainerKind::Map(order) = top.kind else {
            return Err(syntax_err(off, "map key inside non-map container"));
        };
        if !top.expect_key {
            return Err(syntax_err(off, "duplicate map key without value"));
        }
        if order == KeyOrder::LexBytes {
            self.check_lex_key(key_span, direct, off)?;
            let top = self.stack.last_mut().expect("checked non-empty");
            top.expect_key = false;
        } else {
            top.expect_key = false;
        }
        self.pending_key = key_span;
        Ok(())
    }

    #[cold]
    fn check_lex_key(
        &mut self,
        key_span: RawSpan,
        direct: Option<&[u8]>,
        off: usize,
    ) -> Result<()> {
        let s = key_span.off as usize;
        let kb: &[u8] = if let Some(b) = direct {
            b
        } else if key_span.in_arena {
            &self.doc.arena_slice()[s..s + key_span.len as usize]
        } else {
            &self.doc.raw_input()[s..s + key_span.len as usize]
        };
        let top = self.stack.last_mut().expect("checked non-empty");
        if top.has_prev_key && &self.lex_keys[top.lex_base..] >= kb {
            return Err(syntax_err(
                off,
                "map keys are not in strict lexicographic byte order",
            ));
        }
        self.lex_keys.truncate(top.lex_base);
        self.lex_keys.extend_from_slice(kb);
        top.has_prev_key = true;
        Ok(())
    }

    #[inline]
    fn get_tag(&self, node_idx: u32) -> u8 {
        self.node_tags
            .iter()
            .rev()
            .find_map(|&(i, t)| (i == node_idx).then_some(t))
            .unwrap_or(0)
    }

    #[inline]
    fn set_tag(&mut self, node_idx: u32, tag: u8) {
        if let Some(slot) = self
            .node_tags
            .iter_mut()
            .rev()
            .find(|(i, _)| *i == node_idx)
        {
            slot.1 = tag;
        } else {
            self.node_tags.push((node_idx, tag));
        }
    }
}

struct FmtBuf64 {
    buf: [u8; 64],
    len: usize,
}

impl core::fmt::Write for FmtBuf64 {
    #[inline]
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let b = s.as_bytes();
        let end = (self.len + b.len()).min(self.buf.len());
        let n = end - self.len;
        self.buf[self.len..end].copy_from_slice(&b[..n]);
        self.len = end;
        Ok(())
    }
}

impl<'src> ValueSink<'src> for DocBuilder<'_, '_> {
    #[inline]
    fn null(&mut self, off: usize) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(off)?;
        self.doc
            .push_leaf(NodeKind::Null, parent, key, RawSpan::default(), false);
        Ok(())
    }

    #[inline]
    fn bool_val(&mut self, v: bool, off: usize) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(off)?;
        self.doc
            .push_leaf(NodeKind::Bool, parent, key, RawSpan::default(), v);
        Ok(())
    }

    #[inline]
    fn number_raw(&mut self, span: RawNumSpan<'src>) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(span.offset as usize)?;
        let val = self.materialize_wire(WireSpan::new(span.raw, span.offset));
        self.doc
            .push_leaf(span.node_kind(), parent, key, val, false);
        Ok(())
    }

    #[inline]
    fn number_val(&mut self, val: ParsedNum, off: usize) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(off)?;
        let mut buf = [0_u8; 24];
        match val {
            ParsedNum::I64(i) => {
                let vspan = self.doc.append_arena(format_i64(i, &mut buf));
                self.doc.push_leaf(NodeKind::Int, parent, key, vspan, false);
            }
            ParsedNum::U64(u) => {
                let vspan = self.doc.append_arena(format_u64(u, &mut buf));
                self.doc.push_leaf(NodeKind::Int, parent, key, vspan, false);
            }
            ParsedNum::F64(f) => {
                use core::fmt::Write as _;
                let mut fbuf = FmtBuf64 {
                    buf: [0_u8; 64],
                    len: 0,
                };
                let _ = write!(fbuf, "{f}");
                let vspan = self.doc.append_arena(&fbuf.buf[..fbuf.len]);
                self.doc
                    .push_leaf(NodeKind::Float, parent, key, vspan, false);
            }
        }
        Ok(())
    }

    #[inline]
    fn str_wire(&mut self, s: WireSpan<'src>) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(s.offset as usize)?;
        let val = self.materialize_wire(s);
        self.doc
            .push_leaf(NodeKind::String, parent, key, val, false);
        Ok(())
    }

    fn str_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(off)?;
        let val = self.materialize_chunks(chunks)?;
        self.doc
            .push_leaf(NodeKind::String, parent, key, val, false);
        Ok(())
    }

    #[inline]
    fn bytes_wire(&mut self, b: WireSpan<'src>) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(b.offset as usize)?;
        let val = self.materialize_wire(b);
        self.doc.push_leaf(NodeKind::Bytes, parent, key, val, false);
        Ok(())
    }

    fn temporal(&mut self, t: TemporalVal, raw: Option<WireSpan<'src>>, off: usize) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(off)?;
        let val = if let Some(ws) = raw {
            self.materialize_wire(ws)
        } else {
            let mut tbuf = [0_u8; 40];
            self.doc.append_arena(t.format_ascii(&mut tbuf))
        };
        self.doc.push_leaf(t.node_kind(), parent, key, val, false);
        Ok(())
    }

    #[inline]
    fn begin_map(&mut self, _len_hint: Option<usize>, order: KeyOrder, off: usize) -> Result<()> {
        self.flush_pending_elem(off)?;
        if self.stack.len() >= self.max_depth {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                off,
                "map nesting exceeds max_depth",
            ));
        }
        let (parent, key) = self.take_parent_and_key(off)?;
        let idx = self
            .doc
            .push_container(NodeKind::Object, parent, key, false, 0, false);
        self.push_open(idx, ContainerKind::Map(order), false);
        Ok(())
    }

    #[inline]
    fn key_wire(&mut self, k: WireSpan<'src>) -> Result<()> {
        let span = self.materialize_wire(k);
        self.accept_key(span, Some(k.bytes), k.offset as usize)
    }

    fn key_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()> {
        let span = self.materialize_chunks(chunks)?;
        self.accept_key(span, None, off)
    }

    #[inline]
    fn end_map(&mut self, off: usize) -> Result<()> {
        self.pop_open(|k| matches!(k, ContainerKind::Map(_)), off)
    }

    #[inline]
    fn begin_seq(&mut self, _len_hint: Option<usize>, off: usize) -> Result<()> {
        self.flush_pending_elem(off)?;
        if self.stack.len() >= self.max_depth {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                off,
                "sequence nesting exceeds max_depth",
            ));
        }
        let (parent, key) = self.take_parent_and_key(off)?;
        let idx = self
            .doc
            .push_container(NodeKind::Array, parent, key, false, 0, false);
        self.push_open(idx, ContainerKind::Seq, false);
        Ok(())
    }

    #[inline]
    fn end_seq(&mut self, off: usize) -> Result<()> {
        self.pop_open(|k| k == ContainerKind::Seq, off)
    }

    fn begin_elem(&mut self, tag: WireSpan<'src>) -> Result<()> {
        self.flush_pending_elem(tag.offset as usize)?;
        let tag = self.materialize_wire(tag);
        self.pending_elem = Some(PendingElem {
            tag,
            arena_off: 0,
            attr_count: 0,
        });
        Ok(())
    }

    fn attr_wire(&mut self, k: WireSpan<'src>, v: WireSpan<'src>) -> Result<()> {
        let Some(mut pe) = self.pending_elem else {
            return Err(syntax_err(
                k.offset as usize,
                "attribute outside open element header",
            ));
        };
        let arena = self.doc.arena_mut();
        if pe.attr_count == 0 {
            pe.arena_off = arena.len() as u32;
            arena.extend_from_slice(&0_u32.to_le_bytes());
        }
        arena.extend_from_slice(&(k.bytes.len() as u32).to_le_bytes());
        arena.extend_from_slice(&(v.bytes.len() as u32).to_le_bytes());
        arena.extend_from_slice(k.bytes);
        arena.extend_from_slice(v.bytes);
        pe.attr_count += 1;
        self.pending_elem = Some(pe);
        Ok(())
    }

    fn attr_chunks(
        &mut self,
        k: WireSpan<'src>,
        v: &mut dyn TextChunks,
        _off: usize,
    ) -> Result<()> {
        let Some(mut pe) = self.pending_elem else {
            return Err(syntax_err(
                k.offset as usize,
                "attribute outside open element header",
            ));
        };
        let arena = self.doc.arena_mut();
        if pe.attr_count == 0 {
            pe.arena_off = arena.len() as u32;
            arena.extend_from_slice(&0_u32.to_le_bytes());
        }
        arena.extend_from_slice(&(k.bytes.len() as u32).to_le_bytes());
        let vlen_pos = arena.len();
        arena.extend_from_slice(&0_u32.to_le_bytes());
        arena.extend_from_slice(k.bytes);
        let val_start = arena.len();
        v.drive(&mut |piece| {
            arena.extend_from_slice(piece);
            Ok(())
        })?;
        let val_len = (arena.len() - val_start) as u32;
        arena[vlen_pos..vlen_pos + 4].copy_from_slice(&val_len.to_le_bytes());
        pe.attr_count += 1;
        self.pending_elem = Some(pe);
        Ok(())
    }

    fn leaf_wire(&mut self, kind: NodeKind, body: WireSpan<'src>) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(body.offset as usize)?;
        let val = self.materialize_wire(body);
        self.doc.push_leaf(kind, parent, key, val, false);
        Ok(())
    }

    fn leaf_chunks(&mut self, kind: NodeKind, body: &mut dyn TextChunks, off: usize) -> Result<()> {
        let (parent, key) = self.take_parent_and_key(off)?;
        let val = self.materialize_chunks(body)?;
        self.doc.push_leaf(kind, parent, key, val, false);
        Ok(())
    }

    fn pi_wire(&mut self, target: WireSpan<'src>, data: WireSpan<'src>) -> Result<()> {
        let (parent, _) = self.take_parent_and_key(target.offset as usize)?;
        let tspan = self.materialize_wire(target);
        let dspan = self.materialize_wire(data);
        self.doc
            .push_leaf(NodeKind::PI, parent, tspan, dspan, false);
        Ok(())
    }

    fn end_elem(&mut self, off: usize) -> Result<()> {
        self.flush_pending_elem(off)?;
        self.pop_open(|k| k == ContainerKind::Elem, off)
    }

    fn select_path(
        &mut self,
        op: u8,
        path: &mut dyn PathStream<'src>,
        policy: &dyn PathPolicy,
        off: usize,
    ) -> Result<()> {
        while self.stack.last().is_some_and(|c| c.synthetic_path) {
            let top = self.stack.pop().expect("checked non-empty");
            self.doc.close_container(top.node_idx);
        }
        if self.doc.node_count() == 0 {
            let root_idx = self.doc.push_container(
                NodeKind::Object,
                TapeNode::NULL_IDX,
                RawSpan::default(),
                false,
                0,
                false,
            );
            self.push_open(root_idx, ContainerKind::Map(KeyOrder::Source), true);
        }
        let mut cur_parent = self.stack.last().map_or(0, |c| c.node_idx);
        let mut saw_any = false;
        while let Some((seg, is_last, seg_off)) = path.next_seg()? {
            saw_any = true;
            let kspan = match seg {
                PathSeg::Wire(ws) => self.materialize_wire(ws),
                PathSeg::Chunks(c) => self.materialize_chunks(c)?,
            };
            let cur_tag = self.get_tag(cur_parent);
            match policy.step(cur_tag, if is_last { op } else { 0 }, seg_off)? {
                PathAction::EnterMap { new_tag } => {
                    let idx = self.doc.push_container(
                        NodeKind::Object,
                        cur_parent,
                        kspan,
                        false,
                        0,
                        false,
                    );
                    self.set_tag(idx, new_tag);
                    self.push_open(idx, ContainerKind::Map(KeyOrder::Source), true);
                    cur_parent = idx;
                }
                PathAction::AppendArrayMap { new_tag } => {
                    let arr_idx = self.doc.push_container(
                        NodeKind::Array,
                        cur_parent,
                        kspan,
                        false,
                        0,
                        false,
                    );
                    self.push_open(arr_idx, ContainerKind::Seq, true);
                    let obj_idx = self.doc.push_container(
                        NodeKind::Object,
                        arr_idx,
                        RawSpan::default(),
                        false,
                        0,
                        false,
                    );
                    self.set_tag(obj_idx, new_tag);
                    self.push_open(obj_idx, ContainerKind::Map(KeyOrder::Source), true);
                    cur_parent = obj_idx;
                }
            }
        }
        if !saw_any {
            return Err(syntax_err(off, "empty section path"));
        }
        Ok(())
    }
}

/// Reusable `'static` L1 transcoding slab for record/row/stanza streams (`0` steady-state heap
/// allocations across arbitrary short-lived `'chunk` buffers).
#[derive(Default)]
pub struct TapeSlab {
    doc: Document<'static>,
}

impl TapeSlab {
    /// Creates an empty reusable [`TapeSlab`].
    #[inline]
    #[must_use]
    pub fn new() -> Self {
        Self {
            doc: Document::new(),
        }
    }

    /// Clears nodes and arena bytes while retaining heap capacities, returning a [`DocBuilder`] that
    /// accepts `ValueSink<'chunk>` events from any short-lived `'chunk` buffer without lifetime pinning.
    #[inline]
    #[must_use]
    pub fn begin_record(&mut self, fmt: Format, max_depth: usize) -> DocBuilder<'_, 'static> {
        DocBuilder::new_slab(&mut self.doc, fmt, max_depth)
    }

    /// Root [`Node`] of the active record inside the slab.
    #[inline]
    #[must_use]
    pub fn root(&self) -> Option<Node<'_, 'static>> {
        self.doc.root()
    }

    /// Creates a [`DocCursor`] over the active record inside the slab.
    #[inline]
    #[must_use]
    pub fn cursor(&self, map_order: WalkOrder, project_elements: bool) -> Option<DocCursor<'_>> {
        self.doc
            .root()
            .map(|r| DocCursor::new(r, map_order, project_elements))
    }

    /// Total active DOM + arena bytes currently occupied in the slab.
    #[inline]
    #[must_use]
    pub fn memory_bytes_used(&self) -> usize {
        self.doc.memory_bytes_used()
    }
}

#[cfg(test)]
mod tests {
    use super::{DocBuilder, TapeSlab};
    use crate::core::error::Result;
    use crate::core::model::cursor::{DocCursor, ValueCursor, WalkEvent};
    use crate::core::model::tape::{Document, Format};
    use crate::core::model::validate::Validator;
    use crate::core::model::{
        CoalescedChunks, KeyOrder, KindMask, NodeKind, NumLexKind, PathAction, PathPolicy, PathSeg,
        PathStream, RawNumSpan, TemporalVal, ValueSink, WalkOrder, WireSpan,
    };

    struct SimpleSectionPolicy;

    impl PathPolicy for SimpleSectionPolicy {
        fn step(&self, current_tag: u8, op: u8, _off: usize) -> Result<PathAction> {
            if op == b'A' {
                Ok(PathAction::AppendArrayMap {
                    new_tag: current_tag.wrapping_add(1),
                })
            } else {
                Ok(PathAction::EnterMap {
                    new_tag: current_tag.wrapping_add(1),
                })
            }
        }
    }

    struct SlicePath<'a> {
        segs: &'a [(&'a [u8], u32)],
        idx: usize,
    }

    impl<'a> PathStream<'a> for SlicePath<'a> {
        fn next_seg(&mut self) -> Result<Option<(PathSeg<'a, '_>, bool, usize)>> {
            if self.idx >= self.segs.len() {
                return Ok(None);
            }
            let (b, off) = self.segs[self.idx];
            self.idx += 1;
            let is_last = self.idx == self.segs.len();
            Ok(Some((
                PathSeg::Wire(WireSpan::new(b, off)),
                is_last,
                off as usize,
            )))
        }
    }

    fn drive_sample_object<'a>(sink: &mut dyn ValueSink<'a>, raw: &'a [u8]) -> Result<()> {
        sink.begin_map(Some(3), KeyOrder::LexBytes, 0)?;
        sink.key_wire(WireSpan::new(&raw[2..3], 2))?;
        sink.number_raw(RawNumSpan {
            raw: &raw[5..7],
            offset: 5,
            kind: NumLexKind::UIntDec,
        })?;
        sink.key_wire(WireSpan::new(&raw[9..10], 9))?;
        let pieces: &[&[u8]] = &[b"hel", &[0xE4, 0xB8], &[0xAD]];
        let mut chunks = CoalescedChunks::new(pieces, 12);
        sink.str_chunks(&mut chunks, 12)?;
        sink.key_wire(WireSpan::new(&raw[15..16], 15))?;
        let d = TemporalVal::date_from_epoch_days(0);
        assert_eq!(d.epoch_days(), Some(0));
        sink.temporal(d, None, 18)?;
        sink.end_map(20)
    }

    #[test]
    fn dyn_sink_validator_docbuilder_slab_and_cursor_roundtrip() {
        assert!(KindMask::NUMBER.contains(NodeKind::Int));
        assert!(KindMask::NUMBER.contains(NodeKind::Float));
        assert!(!KindMask::NONE.contains(NodeKind::Null));

        let raw = br#"{"a":42,"b":0,"c":1}"#;

        let mut val = Validator::new(64);
        drive_sample_object(&mut val, raw).expect("validator accepts sorted object");
        val.finish(raw.len()).expect("clean close");
        assert_eq!(val.root_values(), 1);

        let mut doc = Document::new();
        let mut builder = DocBuilder::new(&mut doc, raw, Format::Json, 64);
        drive_sample_object(&mut builder, raw).expect("doc builder succeeds");
        builder.finish(raw.len()).expect("builder finish");

        let root = doc.root().expect("root exists");
        assert_eq!(root.get("a").and_then(|n| n.as_i64()), Some(42));
        assert_eq!(root.get("b").and_then(|n| n.as_str()), Some("hel中"));
        assert_eq!(root.get("c").and_then(|n| n.as_str()), Some("1970-01-01"));

        let mut cursor = DocCursor::new(root, WalkOrder::LexBytes, true);
        let dyn_cur: &mut dyn ValueCursor<'_> = &mut cursor;
        let mut keys = Vec::new();
        while let Some(ev) = dyn_cur.next_event() {
            if let WalkEvent::MapKey { key, .. } = ev {
                keys.push(key);
            }
        }
        assert_eq!(keys, vec!["a", "b", "c"]);

        let mut slab = TapeSlab::new();
        for n in [b"10".as_slice(), b"20".as_slice()] {
            let local_buf = [b'k', b'=', n[0], n[1]];
            let mut rec = slab.begin_record(Format::Ini, 32);
            let segs = [(b"sec".as_slice(), 0_u32)];
            let mut ps = SlicePath {
                segs: &segs,
                idx: 0,
            };
            rec.select_path(b'M', &mut ps, &SimpleSectionPolicy, 0)
                .unwrap();
            rec.key_wire(WireSpan::new(&local_buf[0..1], 0)).unwrap();
            rec.number_raw(RawNumSpan {
                raw: &local_buf[2..4],
                offset: 2,
                kind: NumLexKind::UIntDec,
            })
            .unwrap();
            rec.finish(4).unwrap();
        }
        let sroot = slab.root().unwrap();
        assert_eq!(
            sroot
                .get("sec")
                .and_then(|s| s.get("k"))
                .and_then(|v| v.as_i64()),
            Some(20)
        );
        assert!(slab.cursor(WalkOrder::Source, true).is_some());
        assert!(slab.memory_bytes_used() > 0);
    }
}
