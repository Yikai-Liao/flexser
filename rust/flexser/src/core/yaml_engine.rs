// SPDX-License-Identifier: MIT

//! Shared single-pass YAML 1.2.2 Core Schema engine (supporting `%YAML`/`%TAG` directives,
//! block and flow collections, literal `|` and folded `>` block scalars, anchors `&`, bounded
//! alias cloning `*`, and merge keys `<<`) lowering onto the 16-byte zero-copy [`Document`] tape.

use crate::core::brace_engine::write_escaped_json_str;
use crate::core::error::{Error, ErrorCode, Result};
use crate::core::escape::decode_unicode_scalar_hex;
use crate::core::simd_scan::{strip_utf8_bom, validate_utf8_at};
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode, hash_key_bytes};

/// Maximum collection and merge nesting depth in YAML 1.2.2 documents, synchronized with C++.
pub const MAX_YAML_DEPTH: usize = 256;

#[derive(Clone, Copy, Default)]
struct ChildSlot {
    hash: u64,
    child_plus_one: u32,
}

#[derive(Clone)]
struct YamlNode {
    kind: NodeKind,
    key: RawSpan,
    val: RawSpan,
    bool_val: bool,
    children: Vec<usize>,
    index: Vec<ChildSlot>,
}

struct YamlTree {
    nodes: Vec<YamlNode>,
}

impl YamlTree {
    fn new() -> Self {
        Self {
            nodes: Vec::with_capacity(32),
        }
    }

    #[inline]
    fn resolve_bytes<'s>(raw: &'s [u8], arena: &'s [u8], span: RawSpan) -> &'s [u8] {
        let s = span.off as usize;
        let e = s + span.len as usize;
        if span.in_arena {
            &arena[s..e]
        } else {
            &raw[s..e]
        }
    }

    fn push_node(&mut self, kind: NodeKind, key: RawSpan, val: RawSpan, bool_val: bool) -> usize {
        let id = self.nodes.len();
        self.nodes.push(YamlNode {
            kind,
            key,
            val,
            bool_val,
            children: Vec::new(),
            index: Vec::new(),
        });
        id
    }

    fn has_key(&self, parent: usize, target: &[u8], hash: u64, raw: &[u8], arena: &[u8]) -> bool {
        let pnode = &self.nodes[parent];
        if pnode.index.is_empty() {
            return pnode
                .children
                .iter()
                .any(|&cid| Self::resolve_bytes(raw, arena, self.nodes[cid].key) == target);
        }
        let mask = pnode.index.len() - 1;
        let mut slot = (hash as usize) & mask;
        loop {
            let entry = pnode.index[slot];
            if entry.child_plus_one == 0 {
                return false;
            }
            let cid = (entry.child_plus_one - 1) as usize;
            if entry.hash == hash && Self::resolve_bytes(raw, arena, self.nodes[cid].key) == target
            {
                return true;
            }
            slot = (slot + 1) & mask;
        }
    }

    fn attach_child(&mut self, parent: usize, child_id: usize, raw: &[u8], arena: &[u8]) {
        self.nodes[parent].children.push(child_id);
        if self.nodes[parent].kind != NodeKind::Object {
            return;
        }
        let count = self.nodes[parent].children.len();
        let cur_cap = self.nodes[parent].index.len();
        if count > 8 && (cur_cap == 0 || count * 2 > cur_cap) {
            let new_cap = if cur_cap == 0 {
                (count * 2).next_power_of_two().max(16)
            } else {
                cur_cap * 2
            };
            let mask = new_cap - 1;
            let mut new_idx = vec![ChildSlot::default(); new_cap];
            let snapshot = self.nodes[parent].children.clone();
            for existing_cid in snapshot {
                let kbytes = Self::resolve_bytes(raw, arena, self.nodes[existing_cid].key);
                let eh = hash_key_bytes(kbytes);
                let mut s = (eh as usize) & mask;
                while new_idx[s].child_plus_one != 0 {
                    s = (s + 1) & mask;
                }
                new_idx[s] = ChildSlot {
                    hash: eh,
                    child_plus_one: (existing_cid as u32) + 1,
                };
            }
            self.nodes[parent].index = new_idx;
        } else if cur_cap > 0 {
            let kbytes = Self::resolve_bytes(raw, arena, self.nodes[child_id].key);
            let h = hash_key_bytes(kbytes);
            let mask = cur_cap - 1;
            let mut s = (h as usize) & mask;
            while self.nodes[parent].index[s].child_plus_one != 0 {
                s = (s + 1) & mask;
            }
            self.nodes[parent].index[s] = ChildSlot {
                hash: h,
                child_plus_one: (child_id as u32) + 1,
            };
        }
    }

    fn attach_unique_child(
        &mut self,
        parent: usize,
        child_id: usize,
        backing: (&[u8], &[u8]),
        err_off: usize,
    ) -> Result<()> {
        let (raw, arena) = backing;
        let kbytes = Self::resolve_bytes(raw, arena, self.nodes[child_id].key);
        let h = hash_key_bytes(kbytes);
        if self.has_key(parent, kbytes, h, raw, arena) {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                err_off,
                "duplicate YAML mapping key",
            ));
        }
        self.attach_child(parent, child_id, raw, arena);
        Ok(())
    }

    fn clone_subtree(
        &mut self,
        src_id: usize,
        new_key: RawSpan,
        budget: &mut usize,
        backing: (&[u8], &[u8]),
        err_off: usize,
    ) -> Result<usize> {
        let (raw, arena) = backing;
        let cost = 16usize + (self.nodes[src_id].val.len as usize);
        if cost > *budget {
            return Err(Error::new(
                ErrorCode::InputTooLarge,
                err_off,
                "YAML alias expansion budget exceeded",
            ));
        }
        *budget -= cost;

        let root_clone = self.push_node(
            self.nodes[src_id].kind,
            new_key,
            self.nodes[src_id].val,
            self.nodes[src_id].bool_val,
        );
        let mut stack: Vec<(usize, usize)> = vec![(src_id, root_clone)];
        while let Some((orig_parent, dst_parent)) = stack.pop() {
            let children_snapshot = self.nodes[orig_parent].children.clone();
            for orig_cid in children_snapshot {
                let c_cost = 16usize
                    + (self.nodes[orig_cid].key.len as usize)
                    + (self.nodes[orig_cid].val.len as usize);
                if c_cost > *budget {
                    return Err(Error::new(
                        ErrorCode::InputTooLarge,
                        err_off,
                        "YAML alias expansion budget exceeded",
                    ));
                }
                *budget -= c_cost;
                let dst_cid = self.push_node(
                    self.nodes[orig_cid].kind,
                    self.nodes[orig_cid].key,
                    self.nodes[orig_cid].val,
                    self.nodes[orig_cid].bool_val,
                );
                self.attach_child(dst_parent, dst_cid, raw, arena);
                if !self.nodes[orig_cid].children.is_empty() {
                    stack.push((orig_cid, dst_cid));
                }
            }
        }
        Ok(root_clone)
    }

    fn merge_mapping_from(
        &mut self,
        dst_map: usize,
        src_map: usize,
        budget: &mut usize,
        backing: (&[u8], &[u8]),
        err_off: usize,
    ) -> Result<()> {
        let (raw, arena) = backing;
        let snapshot = self.nodes[src_map].children.clone();
        for src_cid in snapshot {
            let kspan = self.nodes[src_cid].key;
            let kbytes = Self::resolve_bytes(raw, arena, kspan);
            let h = hash_key_bytes(kbytes);
            if !self.has_key(dst_map, kbytes, h, raw, arena) {
                let cloned = self.clone_subtree(src_cid, kspan, budget, backing, err_off)?;
                self.attach_child(dst_map, cloned, raw, arena);
            }
        }
        Ok(())
    }

    fn emit_into(&self, root_id: usize, doc: &mut Document<'_>) {
        enum Frame {
            Enter { node_id: usize, tape_parent: u32 },
            Close { tape_idx: u32 },
        }
        let mut stack = Vec::with_capacity(32);
        stack.push(Frame::Enter {
            node_id: root_id,
            tape_parent: TapeNode::NULL_IDX,
        });
        while let Some(frame) = stack.pop() {
            match frame {
                Frame::Close { tape_idx } => doc.close_container(tape_idx),
                Frame::Enter {
                    node_id,
                    tape_parent,
                } => {
                    let node = &self.nodes[node_id];
                    match node.kind {
                        NodeKind::Object | NodeKind::Array => {
                            let idx = doc.push_container(
                                node.kind,
                                tape_parent,
                                node.key,
                                false,
                                0,
                                false,
                            );
                            stack.push(Frame::Close { tape_idx: idx });
                            for &cid in node.children.iter().rev() {
                                stack.push(Frame::Enter {
                                    node_id: cid,
                                    tape_parent: idx,
                                });
                            }
                        }
                        _ => {
                            doc.push_leaf(
                                node.kind,
                                tape_parent,
                                node.key,
                                node.val,
                                node.bool_val,
                            );
                        }
                    }
                }
            }
        }
    }
}

#[inline]
const fn is_yaml_ws(b: u8) -> bool {
    matches!(b, b' ' | b'\t')
}

#[inline]
const fn is_yaml_eol(b: u8) -> bool {
    matches!(b, b'\n' | b'\r')
}

#[inline]
const fn is_yaml_forbidden_ctrl(b: u8) -> bool {
    (b < 0x20 && !matches!(b, b'\t' | b'\n' | b'\r')) || b == 0x7F
}

#[inline]
fn matches_yaml_kw_case(bytes: &[u8], lower: &[u8]) -> bool {
    bytes == lower
        || (bytes.len() == lower.len()
            && bytes[0] == lower[0].to_ascii_uppercase()
            && (bytes[1..] == lower[1..]
                || bytes[1..]
                    .iter()
                    .zip(&lower[1..])
                    .all(|(&a, &e)| a == e.to_ascii_uppercase())))
}

fn classify_yaml_number_kind(bytes: &[u8]) -> NodeKind {
    let u = if !bytes.is_empty() && matches!(bytes[0], b'+' | b'-') {
        &bytes[1..]
    } else {
        bytes
    };
    if u.is_empty() {
        return NodeKind::String;
    }
    if u.len() > 2 && u[0] == b'0' && matches!(u[1], b'x' | b'o') {
        let radix = if u[1] == b'x' { 16u32 } else { 8u32 };
        let ok = u[2..].iter().all(|&b| match b {
            b'0'..=b'9' => ((b - b'0') as u32) < radix,
            b'a'..=b'f' => (10 + (b - b'a') as u32) < radix,
            b'A'..=b'F' => (10 + (b - b'A') as u32) < radix,
            _ => false,
        });
        return if ok { NodeKind::Int } else { NodeKind::String };
    }
    if u.len() == 4 && u[0] == b'.' && matches_yaml_kw_case(&u[1..], b"inf") {
        return NodeKind::Float;
    }
    if bytes.len() == 4
        && bytes[0] == b'.'
        && (matches_yaml_kw_case(&bytes[1..], b"nan") || &bytes[1..] == b"NaN")
    {
        return NodeKind::Float;
    }
    let mut i = 0usize;
    let lead_start = i;
    while i < u.len() && u[i].is_ascii_digit() {
        i += 1;
    }
    let had_lead = i > lead_start;
    if had_lead && i == u.len() {
        return NodeKind::Int;
    }
    let mut mant = had_lead;
    if i < u.len() && u[i] == b'.' {
        i += 1;
        let fs = i;
        while i < u.len() && u[i].is_ascii_digit() {
            i += 1;
        }
        mant = (i > fs) || mant;
    }
    if mant && i < u.len() && matches!(u[i], b'e' | b'E') {
        i += 1;
        if i < u.len() && matches!(u[i], b'+' | b'-') {
            i += 1;
        }
        let es = i;
        while i < u.len() && u[i].is_ascii_digit() {
            i += 1;
        }
        mant = i > es;
    }
    if mant && i == u.len() {
        NodeKind::Float
    } else {
        NodeKind::String
    }
}

fn classify_yaml_core_scalar(bytes: &[u8]) -> (NodeKind, bool) {
    if bytes.is_empty() || bytes == [0x7E] || matches_yaml_kw_case(bytes, b"null") {
        return (NodeKind::Null, false);
    }
    if matches_yaml_kw_case(bytes, b"true") {
        return (NodeKind::Bool, true);
    }
    if matches_yaml_kw_case(bytes, b"false") {
        return (NodeKind::Bool, false);
    }
    if bytes[0].is_ascii_digit() {
        if bytes.iter().all(u8::is_ascii_digit) {
            return (NodeKind::Int, false);
        }
        return (classify_yaml_number_kind(bytes), false);
    }
    if matches!(bytes[0], b'+' | b'-' | b'.') {
        return (classify_yaml_number_kind(bytes), false);
    }
    (NodeKind::String, false)
}

fn decode_yaml_dq_escape(
    src: &[u8],
    pos: &mut usize,
    base_off: usize,
    esc_off: usize,
    out: &mut Vec<u8>,
) -> Result<bool> {
    if *pos >= src.len() {
        return Err(Error::new(
            ErrorCode::UnclosedQuote,
            base_off + esc_off,
            "unterminated escape in YAML double-quoted string",
        ));
    }
    let c = src[*pos];
    *pos += 1;
    if is_yaml_eol(c) {
        if c == b'\r' && *pos < src.len() && src[*pos] == b'\n' {
            *pos += 1;
        }
        while *pos < src.len() && is_yaml_ws(src[*pos]) {
            *pos += 1;
        }
        return Ok(true);
    }
    match c {
        b'0' => out.push(0),
        b'a' => out.push(0x07),
        b'b' => out.push(0x08),
        b't' | b'\t' => out.push(b'\t'),
        b'n' => out.push(b'\n'),
        b'v' => out.push(0x0B),
        b'f' => out.push(0x0C),
        b'r' => out.push(b'\r'),
        b'e' => out.push(0x1B),
        b' ' => out.push(b' '),
        b'"' => out.push(b'"'),
        b'/' => out.push(b'/'),
        b'\\' => out.push(b'\\'),
        b'N' => out.extend_from_slice(&[0xC2, 0x85]),
        b'_' => out.extend_from_slice(&[0xC2, 0xA0]),
        b'L' => out.extend_from_slice(&[0xE2, 0x80, 0xA8]),
        b'P' => out.extend_from_slice(&[0xE2, 0x80, 0xA9]),
        b'x' | b'u' | b'U' => {
            let digits = match c {
                b'x' => 2,
                b'u' => 4,
                _ => 8,
            };
            let mut utf8_buf = [0u8; 4];
            let enc = decode_unicode_scalar_hex(
                &src[*pos..],
                digits,
                base_off + *pos,
                base_off + esc_off,
                &mut utf8_buf,
            )?;
            *pos += digits;
            out.extend_from_slice(enc);
        }
        _ => {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                base_off + esc_off,
                "unknown escape sequence in YAML double-quoted string",
            ));
        }
    }
    Ok(false)
}

#[derive(Clone, Default)]
struct YamlProps {
    anchor: Vec<u8>,
    tag: Vec<u8>,
}

#[derive(Clone, Copy)]
struct YamlScalar {
    span: RawSpan,
    kind: NodeKind,
    plain: bool,
    is_merge_key: bool,
    bool_val: bool,
    err_off: usize,
}

#[derive(Clone)]
struct AnchorRec {
    name: Vec<u8>,
    node_id: usize,
    open: bool,
}

#[derive(Clone)]
struct TagHandle {
    handle: Vec<u8>,
    prefix: Vec<u8>,
}

struct BlockLine {
    off: usize,
    len: usize,
    sp: i32,
    blank: bool,
    more: bool,
}

struct YamlParser<'a> {
    raw: &'a [u8],
    src: &'a [u8],
    bom: usize,
    pos: usize,
    budget: usize,
    arena: Vec<u8>,
    tree: YamlTree,
    anchors: Vec<AnchorRec>,
    tag_handles: Vec<TagHandle>,
}

impl<'a> YamlParser<'a> {
    fn new(raw: &'a [u8], src: &'a [u8], bom: usize) -> Self {
        let budget = src.len() + src.len().min(131_072) * 64 + 1_048_576;
        let tag_handles = vec![
            TagHandle {
                handle: b"!".to_vec(),
                prefix: b"!".to_vec(),
            },
            TagHandle {
                handle: b"!!".to_vec(),
                prefix: b"tag:yaml.org,2002:".to_vec(),
            },
        ];
        Self {
            raw,
            src,
            bom,
            pos: 0,
            budget,
            arena: Vec::new(),
            tree: YamlTree::new(),
            anchors: Vec::new(),
            tag_handles,
        }
    }

    #[inline]
    fn abs_off(&self, local: usize) -> usize {
        self.bom + local
    }

    #[inline]
    fn eof(&self) -> bool {
        self.pos >= self.src.len()
    }

    #[inline]
    fn peek(&self, ahead: usize) -> u8 {
        self.src.get(self.pos + ahead).copied().unwrap_or(0)
    }

    #[inline]
    fn charge(&mut self, units: usize, err_off: usize) -> Result<()> {
        if units > self.budget {
            return Err(Error::new(
                ErrorCode::InputTooLarge,
                err_off,
                "YAML expansion budget exceeded",
            ));
        }
        self.budget -= units;
        Ok(())
    }

    #[inline]
    fn current_column(&self) -> i32 {
        let mut p = self.pos;
        while p > 0 && !is_yaml_eol(self.src[p - 1]) {
            p -= 1;
        }
        (self.pos - p) as i32
    }

    #[inline]
    fn at_line_start(&self) -> bool {
        self.pos == 0 || is_yaml_eol(self.src[self.pos - 1])
    }

    #[inline]
    fn at_doc_marker(&self, m: u8) -> bool {
        self.at_line_start()
            && self.pos + 3 <= self.src.len()
            && self.src[self.pos] == m
            && self.src[self.pos + 1] == m
            && self.src[self.pos + 2] == m
            && (self.pos + 3 == self.src.len()
                || is_yaml_ws(self.src[self.pos + 3])
                || is_yaml_eol(self.src[self.pos + 3]))
    }

    #[inline]
    fn at_doc_end_or_start(&self) -> bool {
        self.at_doc_marker(b'-') || self.at_doc_marker(b'.')
    }

    #[inline]
    fn at_indicator_at(&self, p: usize, c: u8, in_flow: bool) -> bool {
        if p >= self.src.len() || self.src[p] != c {
            return false;
        }
        if p + 1 >= self.src.len() {
            return true;
        }
        let nx = self.src[p + 1];
        is_yaml_ws(nx) || is_yaml_eol(nx) || (in_flow && matches!(nx, b',' | b'}' | b']'))
    }

    #[inline]
    fn at_indicator(&self, c: u8, in_flow: bool) -> bool {
        self.at_indicator_at(self.pos, c, in_flow)
    }

    #[inline]
    fn skip_inline_ws(&mut self) {
        while !self.eof() && is_yaml_ws(self.src[self.pos]) {
            self.pos += 1;
        }
    }

    fn skip_comment_to_eol(&mut self) -> Result<()> {
        let start = self.pos;
        while !self.eof() && !is_yaml_eol(self.src[self.pos]) {
            let b = self.src[self.pos];
            if is_yaml_forbidden_ctrl(b) {
                let _ = validate_utf8_at(&self.src[start..self.pos], self.abs_off(start))?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "forbidden control byte in YAML comment",
                ));
            }
            self.pos += 1;
        }
        let _ = validate_utf8_at(&self.src[start..self.pos], self.abs_off(start))?;
        Ok(())
    }

    #[inline]
    fn consume_newline(&mut self) -> bool {
        if self.eof() || !is_yaml_eol(self.src[self.pos]) {
            return false;
        }
        let first = self.src[self.pos];
        self.pos += 1;
        if first == b'\r' && !self.eof() && self.src[self.pos] == b'\n' {
            self.pos += 1;
        }
        true
    }

    fn consume_line_tail(&mut self) -> Result<()> {
        self.skip_inline_ws();
        if !self.eof() && self.peek(0) == b'#' {
            self.skip_comment_to_eol()?;
        }
        let _ = self.consume_newline();
        Ok(())
    }

    fn finish_line(&mut self, msg: &'static str) -> Result<()> {
        self.skip_inline_ws();
        if !self.eof() && self.peek(0) == b'#' {
            self.skip_comment_to_eol()?;
        }
        if self.eof() || self.consume_newline() {
            Ok(())
        } else {
            let b = self.src[self.pos];
            if b >= 0x80 {
                let _ = validate_utf8_at(
                    &self.src[self.pos..(self.pos + 4).min(self.src.len())],
                    self.abs_off(self.pos),
                )?;
            }
            Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                msg,
            ))
        }
    }

    fn skip_blank_and_comments(&mut self) -> Result<()> {
        loop {
            let lh = self.pos;
            self.skip_inline_ws();
            if self.eof() {
                return Ok(());
            }
            if self.src[self.pos] == b'#' {
                self.skip_comment_to_eol()?;
                if !self.consume_newline() {
                    return Ok(());
                }
                continue;
            }
            if is_yaml_eol(self.src[self.pos]) {
                let _ = self.consume_newline();
                continue;
            }
            if lh == 0 || is_yaml_eol(self.src[lh - 1]) {
                self.pos = lh;
            }
            return Ok(());
        }
    }

    fn skip_flow_ws(&mut self) -> Result<()> {
        loop {
            while !self.eof() && (is_yaml_ws(self.src[self.pos]) || is_yaml_eol(self.src[self.pos]))
            {
                self.pos += 1;
            }
            if !self.eof() && self.src[self.pos] == b'#' {
                self.skip_comment_to_eol()?;
                continue;
            }
            return Ok(());
        }
    }

    fn check_prolog(&mut self) -> Result<()> {
        if self.raw.len() >= 2 && matches!((self.raw[0], self.raw[1]), (0xFF, 0xFE) | (0xFE, 0xFF))
        {
            return Err(Error::new(
                ErrorCode::InvalidUtf8,
                0,
                "UTF-16 BOM is not supported in YAML 1.2",
            ));
        }

        let mut saw_yaml = false;
        let mut saw_any = false;
        loop {
            self.skip_blank_and_comments()?;
            if self.eof() {
                if saw_any {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "YAML directives require trailing '---'",
                    ));
                }
                return Ok(());
            }
            if self.at_doc_marker(b'-') {
                self.pos += 3;
                self.skip_inline_ws();
                if !self.eof() && self.peek(0) == b'#' {
                    self.skip_comment_to_eol()?;
                }
                return Ok(());
            }
            if !self.at_line_start() || self.peek(0) != b'%' {
                if saw_any {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "expected '---' after YAML directives",
                    ));
                }
                return Ok(());
            }
            saw_any = true;
            let doff = self.pos;
            self.pos += 1;
            let ns = self.pos;
            while !self.eof() && !is_yaml_ws(self.peek(0)) && !is_yaml_eol(self.peek(0)) {
                self.pos += 1;
            }
            let dname = &self.src[ns..self.pos];
            let _ = validate_utf8_at(dname, self.abs_off(ns))?;
            if dname == b"YAML" {
                if saw_yaml {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(doff),
                        "duplicate %YAML directive",
                    ));
                }
                saw_yaml = true;
                self.skip_inline_ws();
                let vs = self.pos;
                while !self.eof() && (self.peek(0).is_ascii_digit() || self.peek(0) == b'.') {
                    self.pos += 1;
                }
                let ver = &self.src[vs..self.pos];
                if ver.len() < 3 || ver[0] != b'1' || ver[1] != b'.' {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(vs),
                        "unsupported %YAML version",
                    ));
                }
                self.finish_line("invalid trailing content in %YAML directive")?;
            } else if dname == b"TAG" {
                self.skip_inline_ws();
                let hs = self.pos;
                if self.peek(0) != b'!' {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "invalid %TAG handle",
                    ));
                }
                self.pos += 1;
                while !self.eof()
                    && !is_yaml_ws(self.peek(0))
                    && self.peek(0) != b'!'
                    && !is_yaml_eol(self.peek(0))
                {
                    self.pos += 1;
                }
                if self.peek(0) == b'!' {
                    self.pos += 1;
                }
                let handle = self.src[hs..self.pos].to_vec();
                let _ = validate_utf8_at(&handle, self.abs_off(hs))?;
                self.skip_inline_ws();
                let ps = self.pos;
                while !self.eof() && !is_yaml_ws(self.peek(0)) && !is_yaml_eol(self.peek(0)) {
                    self.pos += 1;
                }
                let prefix = self.src[ps..self.pos].to_vec();
                let _ = validate_utf8_at(&prefix, self.abs_off(ps))?;
                if prefix.is_empty() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(ps),
                        "missing %TAG prefix",
                    ));
                }
                self.finish_line("invalid trailing content in %TAG directive")?;
                if let Some(existing) = self.tag_handles.iter_mut().find(|th| th.handle == handle) {
                    existing.prefix = prefix;
                } else {
                    self.tag_handles.push(TagHandle { handle, prefix });
                }
            } else {
                self.skip_comment_to_eol()?;
                let _ = self.consume_newline();
            }
        }
    }

    fn finish_stream(&mut self) -> Result<()> {
        while !self.eof() {
            if self.at_doc_marker(b'.') {
                self.pos += 3;
                self.finish_line("invalid content after '...' document end")?;
            }
            self.skip_blank_and_comments()?;
            if !self.eof() && !self.at_doc_marker(b'.') {
                let b = self.src[self.pos];
                if b >= 0x80 {
                    let _ = validate_utf8_at(
                        &self.src[self.pos..(self.pos + 4).min(self.src.len())],
                        self.abs_off(self.pos),
                    )?;
                }
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "unexpected trailing content or multiple documents in YAML stream",
                ));
            }
        }
        Ok(())
    }

    fn advance_to_block_token(&mut self, min_tab_free: i32) -> Result<i32> {
        self.skip_blank_and_comments()?;
        if self.eof() {
            return Ok(-1);
        }
        if !self.at_line_start() {
            self.skip_inline_ws();
            return Ok(self.current_column());
        }
        let ls = self.pos;
        while !self.eof() && self.src[self.pos] == b' ' {
            self.pos += 1;
        }
        if !self.eof() && self.src[self.pos] == b'\t' {
            let sp = (self.pos - ls) as i32;
            let mut p = self.pos;
            while p < self.src.len() && is_yaml_ws(self.src[p]) {
                p += 1;
            }
            if p < self.src.len()
                && !is_yaml_eol(self.src[p])
                && self.src[p] != b'#'
                && (sp <= min_tab_free || matches!(self.src[p], b'-' | b'?' | b':'))
            {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "tabs are forbidden for YAML block indentation",
                ));
            }
        }
        Ok((self.pos - ls) as i32)
    }

    fn has_key_colon_ahead(&self, in_flow: bool) -> bool {
        if self.eof() {
            return false;
        }
        let c0 = self.src[self.pos];
        if !in_flow && self.at_indicator(b'-', false) {
            return false;
        }
        if !in_flow && self.at_indicator(b'?', false) {
            return true;
        }
        if matches!(c0, b'[' | b'{')
            || (!in_flow && matches!(c0, b'|' | b'>'))
            || (in_flow && c0 == b'*')
        {
            return false;
        }
        let mut p = self.pos;
        if matches!(c0, b'"' | b'\'') {
            let q = self.src[p];
            p += 1;
            while p < self.src.len() && !is_yaml_eol(self.src[p]) {
                if self.src[p] == b'\\' && q == b'"' && p + 1 < self.src.len() {
                    p += 2;
                    continue;
                }
                if self.src[p] == b'\''
                    && q == b'\''
                    && p + 1 < self.src.len()
                    && self.src[p + 1] == b'\''
                {
                    p += 2;
                    continue;
                }
                if self.src[p] == q {
                    p += 1;
                    while p < self.src.len() && is_yaml_ws(self.src[p]) {
                        p += 1;
                    }
                    return p < self.src.len()
                        && self.src[p] == b':'
                        && (p + 1 == self.src.len()
                            || is_yaml_ws(self.src[p + 1])
                            || is_yaml_eol(self.src[p + 1])
                            || (in_flow && matches!(self.src[p + 1], b',' | b']')));
                }
                p += 1;
            }
            return false;
        }
        while p < self.src.len() && !is_yaml_eol(self.src[p]) {
            let c = self.src[p];
            if in_flow && matches!(c, b',' | b']' | b'[' | b'{' | b'}') {
                return false;
            }
            if c == b'#' && p > self.pos && is_yaml_ws(self.src[p - 1]) {
                return false;
            }
            if c == b':'
                && (p + 1 == self.src.len()
                    || is_yaml_ws(self.src[p + 1])
                    || is_yaml_eol(self.src[p + 1])
                    || (in_flow && matches!(self.src[p + 1], b',' | b']')))
            {
                return true;
            }
            p += 1;
        }
        false
    }

    fn push_arena_span(&mut self, bytes: &[u8]) -> RawSpan {
        let off = self.arena.len() as u32;
        let len = bytes.len() as u32;
        self.arena.extend_from_slice(bytes);
        RawSpan {
            off,
            len,
            in_arena: true,
        }
    }

    fn resolve_span(&self, span: RawSpan) -> &[u8] {
        YamlTree::resolve_bytes(self.raw, &self.arena, span)
    }

    fn register_anchor(&mut self, name: &[u8], node_id: usize, open: bool) -> Option<usize> {
        if name.is_empty() {
            return None;
        }
        if let Some(idx) = self.anchors.iter().position(|a| a.name == name) {
            self.anchors[idx].node_id = node_id;
            self.anchors[idx].open = open;
            Some(idx)
        } else {
            let idx = self.anchors.len();
            self.anchors.push(AnchorRec {
                name: name.to_vec(),
                node_id,
                open,
            });
            Some(idx)
        }
    }

    fn close_anchor(&mut self, anchor_idx: Option<usize>) {
        if let Some(idx) = anchor_idx
            && let Some(rec) = self.anchors.get_mut(idx)
        {
            rec.open = false;
        }
    }

    fn lookup_closed_anchor(&self, name: &[u8], err_off: usize) -> Result<usize> {
        let Some(rec) = self.anchors.iter().find(|a| a.name == name) else {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                err_off,
                "unknown YAML alias",
            ));
        };
        if rec.open {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                err_off,
                "cyclic self-referential YAML alias",
            ));
        }
        Ok(rec.node_id)
    }

    fn parse_alias_name(&mut self) -> Result<(Vec<u8>, usize)> {
        let aoff = self.abs_off(self.pos);
        self.pos += 1;
        let st = self.pos;
        while !self.eof()
            && !is_yaml_ws(self.peek(0))
            && !is_yaml_eol(self.peek(0))
            && !matches!(self.peek(0), b',' | b'[' | b']' | b'{' | b'}')
            && !self.at_indicator(b':', true)
        {
            self.pos += 1;
        }
        let slice = &self.src[st..self.pos];
        let _ = validate_utf8_at(slice, self.abs_off(st))?;
        if slice.is_empty() {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                aoff,
                "empty YAML alias",
            ));
        }
        Ok((slice.to_vec(), aoff))
    }

    fn parse_properties(&mut self, in_flow: bool) -> Result<YamlProps> {
        let mut props = YamlProps::default();
        for _ in 0..2 {
            if in_flow {
                self.skip_flow_ws()?;
            } else {
                self.skip_inline_ws();
            }
            if self.peek(0) == b'&' && props.anchor.is_empty() {
                let aoff = self.abs_off(self.pos);
                self.pos += 1;
                let st = self.pos;
                while !self.eof()
                    && !is_yaml_ws(self.peek(0))
                    && !is_yaml_eol(self.peek(0))
                    && !matches!(self.peek(0), b',' | b'[' | b']' | b'{' | b'}')
                {
                    self.pos += 1;
                }
                let slice = &self.src[st..self.pos];
                let _ = validate_utf8_at(slice, self.abs_off(st))?;
                if slice.is_empty() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        aoff,
                        "empty YAML anchor",
                    ));
                }
                props.anchor = slice.to_vec();
            } else if self.peek(0) == b'!' && props.tag.is_empty() {
                let toff_local = self.pos;
                let toff = self.abs_off(toff_local);
                self.pos += 1;
                if self.peek(0) == b'<' {
                    self.pos += 1;
                    let us = self.pos;
                    while !self.eof()
                        && self.peek(0) != b'>'
                        && !is_yaml_ws(self.peek(0))
                        && !is_yaml_eol(self.peek(0))
                    {
                        self.pos += 1;
                    }
                    if self.peek(0) != b'>' || self.pos == us {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            toff,
                            "malformed verbatim YAML tag",
                        ));
                    }
                    let slice = &self.src[us..self.pos];
                    let _ = validate_utf8_at(slice, self.abs_off(us))?;
                    self.pos += 1;
                    props.tag = slice.to_vec();
                } else {
                    let ts = self.pos;
                    while !self.eof()
                        && !is_yaml_ws(self.peek(0))
                        && !is_yaml_eol(self.peek(0))
                        && !matches!(self.peek(0), b',' | b'[' | b']' | b'{' | b'}')
                        && !self.at_indicator(b':', false)
                    {
                        self.pos += 1;
                    }
                    let rest = &self.src[ts..self.pos];
                    let _ = validate_utf8_at(rest, self.abs_off(ts))?;
                    if rest.is_empty() {
                        props.tag = b"!".to_vec();
                    } else if rest[0] == b'!' {
                        let pfx = self
                            .tag_handles
                            .iter()
                            .find(|th| th.handle == b"!!")
                            .map_or(b"tag:yaml.org,2002:".as_slice(), |th| &th.prefix);
                        let mut full = pfx.to_vec();
                        full.extend_from_slice(&rest[1..]);
                        props.tag = full;
                    } else if let Some(b2) = rest.iter().position(|&c| c == b'!') {
                        let hname = &self.src[toff_local..toff_local + b2 + 2];
                        let Some(th) = self.tag_handles.iter().find(|th| th.handle == hname) else {
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                toff,
                                "undeclared %TAG handle",
                            ));
                        };
                        let mut full = th.prefix.clone();
                        full.extend_from_slice(&rest[b2 + 1..]);
                        props.tag = full;
                    } else {
                        props.tag = self.src[toff_local..self.pos].to_vec();
                    }
                }
            } else {
                break;
            }
        }
        Ok(props)
    }

    fn apply_scalar_tag(&self, tok: &mut YamlScalar, tag: &[u8], err_off: usize) -> Result<()> {
        let text = self.resolve_span(tok.span);
        if tag.is_empty() {
            if tok.plain {
                let (k, bv) = classify_yaml_core_scalar(text);
                tok.kind = k;
                tok.bool_val = bv;
                tok.is_merge_key = text == b"<<";
            } else {
                tok.kind = NodeKind::String;
                tok.is_merge_key = false;
            }
            return Ok(());
        }
        if tag == b"!" || tag == b"tag:yaml.org,2002:str" {
            tok.kind = NodeKind::String;
            tok.is_merge_key = false;
            return Ok(());
        }
        if tag == b"tag:yaml.org,2002:merge" {
            tok.kind = NodeKind::String;
            tok.is_merge_key = text == b"<<";
            return Ok(());
        }
        let Some(sfx) = tag.strip_prefix(b"tag:yaml.org,2002:") else {
            tok.kind = NodeKind::String;
            return Ok(());
        };
        let (inferred, bv) = classify_yaml_core_scalar(text);
        match sfx {
            b"null" if inferred == NodeKind::Null => {
                tok.kind = NodeKind::Null;
                Ok(())
            }
            b"bool" if inferred == NodeKind::Bool => {
                tok.kind = NodeKind::Bool;
                tok.bool_val = bv;
                Ok(())
            }
            b"int" if inferred == NodeKind::Int => {
                tok.kind = NodeKind::Int;
                Ok(())
            }
            b"float" if matches!(inferred, NodeKind::Int | NodeKind::Float) => {
                tok.kind = NodeKind::Float;
                Ok(())
            }
            _ => Err(Error::new(
                ErrorCode::InvalidSyntax,
                err_off,
                "invalid or mismatched YAML core scalar tag",
            )),
        }
    }

    fn validate_container_tag(kind: NodeKind, tag: &[u8], err_off: usize) -> Result<()> {
        if tag.is_empty() || tag == b"!" || !tag.starts_with(b"tag:yaml.org,2002:") {
            return Ok(());
        }
        let ok = (kind == NodeKind::Array && tag == b"tag:yaml.org,2002:seq")
            || (kind == NodeKind::Object && tag == b"tag:yaml.org,2002:map");
        if ok {
            Ok(())
        } else {
            Err(Error::new(
                ErrorCode::InvalidSyntax,
                err_off,
                "mismatched YAML container tag",
            ))
        }
    }

    fn parse_quoted_scalar(
        &mut self,
        q: u8,
        min_cont_indent: i32,
        in_flow: bool,
    ) -> Result<YamlScalar> {
        let q_open = self.pos;
        self.pos += 1;
        let raw_start = self.pos;
        let mut chunk = raw_start;
        let mut scratch = Vec::new();
        let mut multi_or_esc = false;

        while !self.eof() {
            let c = self.src[self.pos];
            if c == q {
                if q == b'\'' && self.pos + 1 < self.src.len() && self.src[self.pos + 1] == b'\'' {
                    let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                    if !multi_or_esc {
                        scratch.extend_from_slice(&self.src[raw_start..self.pos]);
                        multi_or_esc = true;
                    } else {
                        scratch.extend_from_slice(&self.src[chunk..self.pos]);
                    }
                    scratch.push(b'\'');
                    self.pos += 2;
                    chunk = self.pos;
                    continue;
                }
                let qc = self.pos;
                let _ = validate_utf8_at(&self.src[chunk..qc], self.abs_off(chunk))?;
                self.pos += 1;
                let span = if multi_or_esc {
                    scratch.extend_from_slice(&self.src[chunk..qc]);
                    self.push_arena_span(&scratch)
                } else {
                    RawSpan {
                        off: self.abs_off(raw_start) as u32,
                        len: (qc - raw_start) as u32,
                        in_arena: false,
                    }
                };
                return Ok(YamlScalar {
                    span,
                    kind: NodeKind::String,
                    plain: false,
                    is_merge_key: false,
                    bool_val: false,
                    err_off: self.abs_off(q_open),
                });
            }
            if c == b'\\' && q == b'"' {
                let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                if !multi_or_esc {
                    scratch.extend_from_slice(&self.src[raw_start..self.pos]);
                    multi_or_esc = true;
                } else {
                    scratch.extend_from_slice(&self.src[chunk..self.pos]);
                }
                let esc_off = self.pos;
                self.pos += 1;
                let mut p = self.pos;
                let esc_nl =
                    decode_yaml_dq_escape(self.src, &mut p, self.bom, esc_off, &mut scratch)?;
                self.pos = p;
                if esc_nl && !in_flow && self.at_doc_end_or_start() {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "document marker inside YAML quoted string",
                    ));
                }
                chunk = self.pos;
                continue;
            }
            if is_yaml_eol(c) {
                let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                if !multi_or_esc {
                    scratch.extend_from_slice(&self.src[raw_start..self.pos]);
                    multi_or_esc = true;
                } else {
                    scratch.extend_from_slice(&self.src[chunk..self.pos]);
                }
                while let Some(&last) = scratch.last() {
                    if is_yaml_ws(last) {
                        scratch.pop();
                    } else {
                        break;
                    }
                }
                let mut empty_lines = 0usize;
                let _ = self.consume_newline();
                loop {
                    let ls = self.pos;
                    self.skip_inline_ws();
                    if self.pos == ls && self.at_doc_end_or_start() {
                        return Err(Error::new(
                            ErrorCode::UnclosedQuote,
                            self.abs_off(q_open),
                            "document marker inside unclosed YAML quote",
                        ));
                    }
                    if !self.eof() && is_yaml_eol(self.src[self.pos]) {
                        empty_lines += 1;
                        let _ = self.consume_newline();
                        continue;
                    }
                    if !in_flow && min_cont_indent > 0 && ((self.pos - ls) as i32) < min_cont_indent
                    {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            self.abs_off(self.pos),
                            "under-indented multiline YAML quoted scalar",
                        ));
                    }
                    break;
                }
                if empty_lines == 0 {
                    scratch.push(b' ');
                } else {
                    scratch.resize(scratch.len() + empty_lines, b'\n');
                }
                chunk = self.pos;
                continue;
            }
            if is_yaml_forbidden_ctrl(c) {
                let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "forbidden control byte in YAML quoted scalar",
                ));
            }
            self.pos += 1;
        }
        let _ = validate_utf8_at(&self.src[chunk..], self.abs_off(chunk))?;
        Err(Error::new(
            ErrorCode::UnclosedQuote,
            self.abs_off(q_open),
            "unclosed YAML quoted scalar",
        ))
    }

    fn parse_block_scalar(&mut self, parent_indent: i32) -> Result<YamlScalar> {
        let hdr_off = self.pos;
        let folded = self.src[self.pos] == b'>';
        self.pos += 1;
        let mut chomp = 0i32;
        let mut exp_ind = 0i32;
        for _ in 0..2 {
            if self.eof() {
                break;
            }
            let c = self.peek(0);
            if matches!(c, b'-' | b'+') && chomp == 0 {
                chomp = if c == b'-' { -1 } else { 1 };
                self.pos += 1;
            } else if matches!(c, b'1'..=b'9') && exp_ind == 0 {
                exp_ind = (c - b'0') as i32;
                self.pos += 1;
            } else {
                break;
            }
        }
        self.skip_inline_ws();
        if !self.eof() && !is_yaml_eol(self.peek(0)) && self.peek(0) != b'#' {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "invalid YAML block scalar header",
            ));
        }
        if !self.eof() && self.peek(0) == b'#' {
            if self.pos > hdr_off + 1 && !is_yaml_ws(self.src[self.pos - 1]) {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "missing space before '#' in YAML block scalar header",
                ));
            }
            self.skip_comment_to_eol()?;
        }
        let _ = self.consume_newline();

        let min_ind = if exp_ind > 0 {
            parent_indent.max(0) + exp_ind
        } else {
            parent_indent + 1
        };
        let mut content_ind = if exp_ind > 0 { min_ind } else { -1 };
        let mut max_lead_sp = 0i32;
        let mut blines: Vec<BlockLine> = Vec::new();

        while !self.eof() {
            let ls = self.pos;
            while !self.eof() && self.src[self.pos] == b' ' {
                self.pos += 1;
            }
            let sp = (self.pos - ls) as i32;
            if sp == 0 && self.at_doc_end_or_start() {
                self.pos = ls;
                break;
            }
            if self.eof() || is_yaml_eol(self.src[self.pos]) {
                let _ = self.consume_newline();
                if content_ind < 0 && sp > max_lead_sp {
                    max_lead_sp = sp;
                }
                blines.push(BlockLine {
                    off: 0,
                    len: 0,
                    sp,
                    blank: true,
                    more: false,
                });
                continue;
            }
            if sp < min_ind || (content_ind >= 0 && sp < content_ind) {
                if self.src[self.pos] == b'\t' && sp < min_ind {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "tab indentation in YAML block scalar",
                    ));
                }
                self.pos = ls;
                break;
            }
            if content_ind < 0 {
                content_ind = sp;
                if max_lead_sp > content_ind {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(ls),
                        "leading blank line exceeds YAML block scalar indentation",
                    ));
                }
            }
            let cb = ls + (content_ind as usize);
            while !self.eof() && !is_yaml_eol(self.src[self.pos]) {
                if is_yaml_forbidden_ctrl(self.src[self.pos]) {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "forbidden control byte in YAML block scalar",
                    ));
                }
                self.pos += 1;
            }
            let sl_len = self.pos - cb;
            let _ = validate_utf8_at(&self.src[cb..cb + sl_len], self.abs_off(cb))?;
            let _ = self.consume_newline();
            let more = sp > content_ind || (sl_len > 0 && self.src[cb] == b'\t');
            blines.push(BlockLine {
                off: cb,
                len: sl_len,
                sp,
                blank: false,
                more,
            });
        }

        let mut last = blines.len();
        while last > 0 && blines[last - 1].blank {
            last -= 1;
        }
        let mut scratch = Vec::new();
        if last > 0 {
            if !folded {
                for (i, bl) in blines[..last].iter().enumerate() {
                    if !bl.blank {
                        scratch.extend_from_slice(&self.src[bl.off..bl.off + bl.len]);
                    } else if content_ind > 0 && bl.sp > content_ind {
                        scratch.resize(scratch.len() + ((bl.sp - content_ind) as usize), b' ');
                    }
                    if i + 1 < last {
                        scratch.push(b'\n');
                    }
                }
            } else {
                let mut i = 0usize;
                while i < last {
                    if blines[i].blank {
                        scratch.push(b'\n');
                        i += 1;
                        continue;
                    }
                    scratch
                        .extend_from_slice(&self.src[blines[i].off..blines[i].off + blines[i].len]);
                    let mut j = i + 1;
                    if j >= last {
                        break;
                    }
                    let mut bcnt = 0usize;
                    while j < last
                        && blines[j].blank
                        && !(content_ind > 0 && blines[j].sp > content_ind)
                    {
                        bcnt += 1;
                        j += 1;
                    }
                    if blines[i].more || (j < last && (blines[j].more || blines[j].blank)) {
                        scratch.resize(scratch.len() + bcnt + 1, b'\n');
                    } else if bcnt == 0 {
                        scratch.push(b' ');
                    } else {
                        scratch.resize(scratch.len() + bcnt, b'\n');
                    }
                    i = j;
                }
            }
            if chomp >= 0 {
                scratch.push(b'\n');
            }
        }
        if chomp == 1 {
            for bl in &blines[last..] {
                if !folded && content_ind > 0 && bl.sp > content_ind {
                    scratch.resize(scratch.len() + ((bl.sp - content_ind) as usize), b' ');
                }
                scratch.push(b'\n');
            }
        }
        let span = self.push_arena_span(&scratch);
        Ok(YamlScalar {
            span,
            kind: NodeKind::String,
            plain: false,
            is_merge_key: false,
            bool_val: false,
            err_off: self.abs_off(hdr_off),
        })
    }

    fn scan_plain_segment(&mut self, in_flow: bool) -> Result<(usize, bool)> {
        let seg_start = self.pos;
        let mut hit_colon = false;
        while !self.eof() {
            let c = self.src[self.pos];
            if is_yaml_eol(c) {
                break;
            }
            if is_yaml_forbidden_ctrl(c) {
                let _ = validate_utf8_at(&self.src[seg_start..self.pos], self.abs_off(seg_start))?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "forbidden control byte in YAML plain scalar",
                ));
            }
            if c == b'#' && self.pos > seg_start && is_yaml_ws(self.src[self.pos - 1]) {
                break;
            }
            if in_flow && matches!(c, b',' | b'[' | b']' | b'{' | b'}') {
                break;
            }
            if self.at_indicator(b':', in_flow) {
                hit_colon = true;
                break;
            }
            self.pos += 1;
        }
        let mut seg_end = self.pos;
        while seg_end > seg_start && is_yaml_ws(self.src[seg_end - 1]) {
            seg_end -= 1;
        }
        let _ = validate_utf8_at(&self.src[seg_start..seg_end], self.abs_off(seg_start))?;
        Ok((seg_end, hit_colon))
    }

    fn parse_plain_scalar(
        &mut self,
        min_cont_indent: i32,
        in_flow: bool,
        stop_at_colon: bool,
    ) -> Result<YamlScalar> {
        let start = self.pos;
        let c0 = self.peek(0);
        if matches!(c0, b'@' | b'`' | b',' | b'[' | b']' | b'{' | b'}') {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(start),
                "invalid starting character for YAML plain scalar",
            ));
        }

        let (first_end, hit_colon) = self.scan_plain_segment(in_flow)?;
        let first_seg = &self.src[start..first_end];
        if first_seg.is_empty() || first_seg == b"-" {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(start),
                "invalid empty or '-' YAML plain scalar",
            ));
        }
        if stop_at_colon || hit_colon {
            return Ok(YamlScalar {
                span: RawSpan {
                    off: self.abs_off(start) as u32,
                    len: first_seg.len() as u32,
                    in_arena: false,
                },
                kind: NodeKind::String,
                plain: true,
                is_merge_key: false,
                bool_val: false,
                err_off: self.abs_off(start),
            });
        }

        let mut scratch = Vec::new();
        let mut is_multi = false;
        loop {
            let saved = self.pos;
            if !self.eof() && self.peek(0) == b'#' {
                break;
            }
            if !self.consume_newline() {
                break;
            }
            let mut empty_lines = 0usize;
            let next_col;
            loop {
                let lh = self.pos;
                while !self.eof() && self.src[self.pos] == b' ' {
                    self.pos += 1;
                }
                let sp = (self.pos - lh) as i32;
                if !self.eof() && self.src[self.pos] == b'\t' {
                    let mut p = self.pos;
                    while p < self.src.len() && is_yaml_ws(self.src[p]) {
                        p += 1;
                    }
                    if p < self.src.len() && !is_yaml_eol(self.src[p]) && self.src[p] != b'#' {
                        if !in_flow && sp < min_cont_indent {
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                self.abs_off(self.pos),
                                "tab indentation in multiline YAML plain scalar",
                            ));
                        }
                        self.skip_inline_ws();
                    }
                }
                if (sp == 0 && self.at_doc_end_or_start())
                    || self.eof()
                    || self.src[self.pos] == b'#'
                {
                    self.pos = saved;
                    next_col = -1;
                    break;
                }
                if is_yaml_eol(self.src[self.pos]) {
                    empty_lines += 1;
                    let _ = self.consume_newline();
                    continue;
                }
                next_col = sp;
                break;
            }
            if next_col < 0
                || (!in_flow && next_col < min_cont_indent)
                || (in_flow && matches!(self.peek(0), b',' | b'[' | b']' | b'{' | b'}'))
                || (!in_flow
                    && (self.at_indicator(b'-', false)
                        || self.at_indicator(b'?', false)
                        || self.at_indicator(b':', false)))
            {
                self.pos = saved;
                break;
            }
            let cs = self.pos;
            let (ce, cc) = self.scan_plain_segment(in_flow)?;
            if cc || ce == cs {
                self.pos = saved;
                break;
            }
            if !is_multi {
                is_multi = true;
                scratch.extend_from_slice(first_seg);
            }
            if empty_lines == 0 {
                scratch.push(b' ');
            } else {
                scratch.resize(scratch.len() + empty_lines, b'\n');
            }
            scratch.extend_from_slice(&self.src[cs..ce]);
        }

        let span = if is_multi {
            self.push_arena_span(&scratch)
        } else {
            RawSpan {
                off: self.abs_off(start) as u32,
                len: first_seg.len() as u32,
                in_arena: false,
            }
        };
        Ok(YamlScalar {
            span,
            kind: NodeKind::String,
            plain: true,
            is_merge_key: false,
            bool_val: false,
            err_off: self.abs_off(start),
        })
    }

    #[inline]
    fn make_empty_scalar(&self, local_off: usize) -> YamlScalar {
        YamlScalar {
            span: RawSpan {
                off: self.abs_off(local_off) as u32,
                len: 0,
                in_arena: false,
            },
            kind: NodeKind::Null,
            plain: true,
            is_merge_key: false,
            bool_val: false,
            err_off: self.abs_off(local_off),
        }
    }

    fn parse_quoted_or_plain(
        &mut self,
        ind: i32,
        in_flow: bool,
        stop_colon: bool,
    ) -> Result<YamlScalar> {
        let b = self.peek(0);
        if matches!(b, b'"' | b'\'') {
            self.parse_quoted_scalar(b, ind, in_flow)
        } else {
            self.parse_plain_scalar(ind, in_flow, stop_colon)
        }
    }

    fn build_null_node(&mut self, key: RawSpan, local_off: usize) -> usize {
        let vspan = RawSpan {
            off: self.abs_off(local_off) as u32,
            len: 0,
            in_arena: false,
        };
        self.tree.push_node(NodeKind::Null, key, vspan, false)
    }

    fn build_scalar_node(
        &mut self,
        key: RawSpan,
        mut tok: YamlScalar,
        props: &YamlProps,
        poff_abs: usize,
    ) -> Result<usize> {
        self.apply_scalar_tag(&mut tok, &props.tag, poff_abs)?;
        let val_span = if tok.kind == NodeKind::Null {
            RawSpan {
                off: tok.err_off as u32,
                len: 0,
                in_arena: false,
            }
        } else {
            tok.span
        };
        let id = self.tree.push_node(tok.kind, key, val_span, tok.bool_val);
        if !props.anchor.is_empty() {
            let _ = self.register_anchor(&props.anchor, id, false);
        }
        Ok(id)
    }

    fn build_alias_clone(&mut self, key: RawSpan) -> Result<usize> {
        let (aname, aoff) = self.parse_alias_name()?;
        let src_id = self.lookup_closed_anchor(&aname, aoff)?;
        self.tree
            .clone_subtree(src_id, key, &mut self.budget, (self.raw, &self.arena), aoff)
    }

    fn parse_key_scalar(&mut self, map_indent: i32, in_flow: bool) -> Result<YamlScalar> {
        if self.peek(0) == b'*' {
            let (aname, aoff) = self.parse_alias_name()?;
            let src_id = self.lookup_closed_anchor(&aname, aoff)?;
            let kn = &self.tree.nodes[src_id];
            if matches!(kn.kind, NodeKind::Object | NodeKind::Array) {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    aoff,
                    "YAML mapping key alias must resolve to a scalar",
                ));
            }
            let span = if kn.kind == NodeKind::Null {
                RawSpan {
                    off: aoff as u32,
                    len: 0,
                    in_arena: false,
                }
            } else {
                kn.val
            };
            return Ok(YamlScalar {
                span,
                kind: kn.kind,
                plain: false,
                is_merge_key: false,
                bool_val: kn.bool_val,
                err_off: aoff,
            });
        }

        let koff_local = self.pos;
        let koff_abs = self.abs_off(koff_local);
        let kprops = self.parse_properties(in_flow)?;
        if in_flow {
            self.skip_flow_ws()?;
        } else {
            self.skip_inline_ws();
        }

        let mut ktok = if self.eof()
            || (!in_flow && (is_yaml_eol(self.peek(0)) || self.peek(0) == b'#'))
            || (in_flow && matches!(self.peek(0), b':' | b',' | b'}'))
        {
            self.make_empty_scalar(koff_local)
        } else if matches!(self.peek(0), b'[' | b'{') {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "YAML mapping key must be a scalar",
            ));
        } else {
            let ind = if in_flow { 0 } else { map_indent + 1 };
            self.parse_quoted_or_plain(ind, in_flow, true)?
        };
        self.apply_scalar_tag(&mut ktok, &kprops.tag, koff_abs)?;
        Ok(ktok)
    }

    fn collect_merge_sources(
        &mut self,
        map_indent: i32,
        in_flow: bool,
        depth: usize,
        merges: &mut Vec<usize>,
    ) -> Result<()> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML merge nesting exceeds maximum depth",
            ));
        }
        if in_flow {
            self.skip_flow_ws()?;
        } else {
            self.skip_inline_ws();
        }

        if !in_flow && (self.eof() || is_yaml_eol(self.peek(0)) || self.peek(0) == b'#') {
            self.consume_line_tail()?;
            let col = self.advance_to_block_token(map_indent)?;
            if col < 0 {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "empty YAML merge value",
                ));
            }
            if self.at_indicator(b'-', false) {
                let seq_ind = col;
                while !self.eof() {
                    let ic = self.advance_to_block_token(seq_ind - 1)?;
                    if ic != seq_ind || self.at_doc_end_or_start() || self.peek(0) != b'-' {
                        break;
                    }
                    self.pos += 1;
                    self.skip_inline_ws();
                    if self.peek(0) != b'*' {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            self.abs_off(self.pos),
                            "expected alias in YAML block merge sequence",
                        ));
                    }
                    let (aname, aoff) = self.parse_alias_name()?;
                    let tid = self.lookup_closed_anchor(&aname, aoff)?;
                    if self.tree.nodes[tid].kind != NodeKind::Object {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            aoff,
                            "YAML merge target must be a mapping",
                        ));
                    }
                    merges.push(tid);
                    self.consume_line_tail()?;
                }
                return Ok(());
            }
        }

        if self.peek(0) == b'*' {
            let (aname, aoff) = self.parse_alias_name()?;
            let tid = self.lookup_closed_anchor(&aname, aoff)?;
            if self.tree.nodes[tid].kind != NodeKind::Object {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    aoff,
                    "YAML merge target must be a mapping",
                ));
            }
            merges.push(tid);
            if !in_flow {
                self.finish_line("trailing content after YAML merge alias")?;
            }
            return Ok(());
        }

        if self.peek(0) == b'[' {
            self.pos += 1;
            self.skip_flow_ws()?;
            while !self.eof() && self.peek(0) != b']' {
                if self.peek(0) == b'*' {
                    let (aname, aoff) = self.parse_alias_name()?;
                    let tid = self.lookup_closed_anchor(&aname, aoff)?;
                    if self.tree.nodes[tid].kind != NodeKind::Object {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            aoff,
                            "YAML merge sequence item must be a mapping",
                        ));
                    }
                    merges.push(tid);
                } else if self.peek(0) == b'{' {
                    let props = YamlProps::default();
                    let mid = self.parse_flow_mapping(RawSpan::default(), depth + 1, &props)?;
                    merges.push(mid);
                } else {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "YAML merge sequence item must be a mapping or alias",
                    ));
                }
                self.skip_flow_ws()?;
                if self.peek(0) == b',' {
                    self.pos += 1;
                    self.skip_flow_ws()?;
                }
            }
            if self.peek(0) != b']' {
                return Err(Error::new(
                    ErrorCode::UnexpectedEof,
                    self.abs_off(self.pos),
                    "unclosed '[' in YAML merge list",
                ));
            }
            self.pos += 1;
            if !in_flow {
                self.finish_line("trailing content after YAML merge sequence")?;
            }
            return Ok(());
        }

        if self.peek(0) == b'{' {
            let props = YamlProps::default();
            let mid = self.parse_flow_mapping(RawSpan::default(), depth + 1, &props)?;
            merges.push(mid);
            if !in_flow {
                self.finish_line("trailing content after YAML merge mapping")?;
            }
            return Ok(());
        }

        Err(Error::new(
            ErrorCode::InvalidSyntax,
            self.abs_off(self.pos),
            "YAML merge target must be a mapping or sequence of mappings",
        ))
    }

    fn apply_merges(&mut self, map_id: usize, merges: &[usize], err_off: usize) -> Result<()> {
        for &src_map in merges {
            self.tree.merge_mapping_from(
                map_id,
                src_map,
                &mut self.budget,
                (self.raw, &self.arena),
                err_off,
            )?;
        }
        Ok(())
    }

    fn parse_flow_sequence(
        &mut self,
        key: RawSpan,
        depth: usize,
        props: &YamlProps,
    ) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML flow sequence exceeds maximum depth",
            ));
        }
        let soff_local = self.pos;
        let soff_abs = self.abs_off(soff_local);
        Self::validate_container_tag(NodeKind::Array, &props.tag, soff_abs)?;
        let arr_id = self
            .tree
            .push_node(NodeKind::Array, key, RawSpan::default(), false);
        let aid = self.register_anchor(&props.anchor, arr_id, true);
        self.pos += 1;
        self.skip_flow_ws()?;

        if self.peek(0) != b']' {
            loop {
                self.charge(1, soff_abs)?;
                self.skip_flow_ws()?;
                if self.eof() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        self.abs_off(self.pos),
                        "unclosed '[' in YAML flow sequence",
                    ));
                }
                let item_id = if self.peek(0) == b':' || self.has_key_colon_ahead(true) {
                    let mp = self.tree.push_node(
                        NodeKind::Object,
                        RawSpan::default(),
                        RawSpan::default(),
                        false,
                    );
                    let mk_span = if self.peek(0) == b':' {
                        RawSpan {
                            off: self.abs_off(self.pos) as u32,
                            len: 0,
                            in_arena: false,
                        }
                    } else {
                        let ktok = self.parse_key_scalar(0, true)?;
                        self.skip_flow_ws()?;
                        if self.peek(0) != b':' {
                            return Err(Error::new(
                                ErrorCode::InvalidSyntax,
                                self.abs_off(self.pos),
                                "expected ':' in compact YAML flow mapping",
                            ));
                        }
                        if ktok.kind == NodeKind::Null {
                            RawSpan {
                                off: ktok.err_off as u32,
                                len: 0,
                                in_arena: false,
                            }
                        } else {
                            ktok.span
                        }
                    };
                    self.pos += 1;
                    self.skip_flow_ws()?;
                    let val_id = if matches!(self.peek(0), b',' | b']') {
                        self.build_null_node(mk_span, self.pos)
                    } else {
                        self.parse_flow_node(mk_span, depth + 1, false)?
                    };
                    self.tree.attach_child(mp, val_id, self.raw, &self.arena);
                    mp
                } else {
                    self.parse_flow_node(RawSpan::default(), depth + 1, false)?
                };
                self.tree
                    .attach_child(arr_id, item_id, self.raw, &self.arena);

                self.skip_flow_ws()?;
                if self.peek(0) == b']' {
                    break;
                }
                if self.peek(0) != b',' {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "expected ',' or ']' in YAML flow sequence",
                    ));
                }
                self.pos += 1;
                self.skip_flow_ws()?;
                if self.peek(0) == b']' {
                    break;
                }
            }
        }
        self.pos += 1;
        self.close_anchor(aid);
        Ok(arr_id)
    }

    fn parse_flow_mapping(
        &mut self,
        key: RawSpan,
        depth: usize,
        props: &YamlProps,
    ) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML flow mapping exceeds maximum depth",
            ));
        }
        let moff_abs = self.abs_off(self.pos);
        Self::validate_container_tag(NodeKind::Object, &props.tag, moff_abs)?;
        let map_id = self
            .tree
            .push_node(NodeKind::Object, key, RawSpan::default(), false);
        let aid = self.register_anchor(&props.anchor, map_id, true);
        self.pos += 1;
        self.skip_flow_ws()?;

        let mut merges = Vec::new();
        if self.peek(0) != b'}' {
            loop {
                self.charge(1, moff_abs)?;
                self.skip_flow_ws()?;
                if self.eof() {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        self.abs_off(self.pos),
                        "unclosed '{' in YAML flow mapping",
                    ));
                }
                if self.at_indicator(b'?', true) {
                    self.pos += 1;
                    self.skip_flow_ws()?;
                }
                let ktok = if self.peek(0) == b':' {
                    self.make_empty_scalar(self.pos)
                } else {
                    self.parse_key_scalar(0, true)?
                };
                self.skip_flow_ws()?;
                let has_colon = self.peek(0) == b':';
                if has_colon {
                    self.pos += 1;
                    self.skip_flow_ws()?;
                }

                if ktok.is_merge_key && has_colon {
                    self.collect_merge_sources(-1, true, depth + 1, &mut merges)?;
                } else {
                    let mk_span = if ktok.kind == NodeKind::Null {
                        RawSpan {
                            off: ktok.err_off as u32,
                            len: 0,
                            in_arena: false,
                        }
                    } else {
                        ktok.span
                    };
                    let val_id = if !has_colon || matches!(self.peek(0), b',' | b'}') {
                        self.build_null_node(mk_span, self.pos)
                    } else {
                        self.parse_flow_node(mk_span, depth + 1, false)?
                    };
                    self.tree.attach_unique_child(
                        map_id,
                        val_id,
                        (self.raw, &self.arena),
                        ktok.err_off,
                    )?;
                }

                self.skip_flow_ws()?;
                if self.peek(0) == b'}' {
                    break;
                }
                if self.peek(0) != b',' {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "expected ',' or '}' in YAML flow mapping",
                    ));
                }
                self.pos += 1;
                self.skip_flow_ws()?;
                if self.peek(0) == b'}' {
                    break;
                }
            }
        }
        self.pos += 1;
        self.apply_merges(map_id, &merges, moff_abs)?;
        self.close_anchor(aid);
        Ok(map_id)
    }

    fn parse_flow_node(&mut self, key: RawSpan, depth: usize, is_key: bool) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML flow node exceeds maximum depth",
            ));
        }
        self.skip_flow_ws()?;
        if self.peek(0) == b'*' {
            return self.build_alias_clone(key);
        }
        let foff_local = self.pos;
        let foff_abs = self.abs_off(foff_local);
        let props = self.parse_properties(true)?;
        self.skip_flow_ws()?;
        if self.peek(0) == b'[' {
            return self.parse_flow_sequence(key, depth, &props);
        }
        if self.peek(0) == b'{' {
            return self.parse_flow_mapping(key, depth, &props);
        }
        let tok = if !self.eof()
            && !matches!(self.peek(0), b',' | b']' | b'}')
            && !(is_key && self.peek(0) == b':')
        {
            self.parse_quoted_or_plain(0, true, is_key)?
        } else {
            self.make_empty_scalar(foff_local)
        };
        self.build_scalar_node(key, tok, &props, foff_abs)
    }

    fn parse_block_sequence(
        &mut self,
        key: RawSpan,
        seq_indent: i32,
        depth: usize,
        props: &YamlProps,
    ) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML block sequence exceeds maximum depth",
            ));
        }
        let soff_abs = self.abs_off(self.pos);
        Self::validate_container_tag(NodeKind::Array, &props.tag, soff_abs)?;
        let seq_id = self
            .tree
            .push_node(NodeKind::Array, key, RawSpan::default(), false);
        let aid = self.register_anchor(&props.anchor, seq_id, true);

        while !self.eof() {
            let col = self.advance_to_block_token(seq_indent - 1)?;
            if col < seq_indent || (col == 0 && self.at_doc_end_or_start()) {
                break;
            }
            if col != seq_indent || !self.at_indicator(b'-', false) {
                if col > seq_indent {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "unexpected indentation in YAML block sequence",
                    ));
                }
                break;
            }
            self.charge(1, self.abs_off(self.pos))?;
            let doff = self.pos;
            self.pos += 1;
            self.skip_inline_ws();
            let item_id = if self.eof() || is_yaml_eol(self.peek(0)) || self.peek(0) == b'#' {
                self.consume_line_tail()?;
                let cc = self.advance_to_block_token(seq_indent)?;
                if cc <= seq_indent || (cc == 0 && self.at_doc_end_or_start()) {
                    self.build_null_node(RawSpan::default(), doff)
                } else {
                    self.parse_block_node(RawSpan::default(), seq_indent, false, depth + 1)?
                }
            } else {
                self.parse_block_node(RawSpan::default(), seq_indent, false, depth + 1)?
            };
            self.tree
                .attach_child(seq_id, item_id, self.raw, &self.arena);
        }

        self.close_anchor(aid);
        Ok(seq_id)
    }

    fn parse_block_mapping(
        &mut self,
        key: RawSpan,
        map_indent: i32,
        depth: usize,
        props: &YamlProps,
    ) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML block mapping exceeds maximum depth",
            ));
        }
        let moff_abs = self.abs_off(self.pos);
        Self::validate_container_tag(NodeKind::Object, &props.tag, moff_abs)?;
        let map_id = self
            .tree
            .push_node(NodeKind::Object, key, RawSpan::default(), false);
        let aid = self.register_anchor(&props.anchor, map_id, true);
        let mut merges = Vec::new();
        let mut first = true;

        while !self.eof() {
            let mut col = map_indent;
            if !first {
                col = self.advance_to_block_token(map_indent - 1)?;
                if col < map_indent || (col == 0 && self.at_doc_end_or_start()) {
                    break;
                }
                if col != map_indent {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "mismatched indentation in YAML block mapping",
                    ));
                }
            }
            let _ = col;
            first = false;
            self.charge(1, self.abs_off(self.pos))?;

            let ktok;
            if self.at_indicator(b'?', false) {
                let qoff = self.pos;
                self.pos += 1;
                self.skip_inline_ws();
                if self.eof() || is_yaml_eol(self.peek(0)) || self.peek(0) == b'#' {
                    self.consume_line_tail()?;
                    let kc = self.advance_to_block_token(map_indent - 1)?;
                    if kc > map_indent {
                        ktok = self.parse_key_scalar(map_indent, false)?;
                        self.consume_line_tail()?;
                    } else {
                        ktok = self.make_empty_scalar(qoff);
                    }
                } else {
                    ktok = self.parse_key_scalar(map_indent, false)?;
                    self.consume_line_tail()?;
                }
                let vc = self.advance_to_block_token(map_indent - 1)?;
                if vc == map_indent && self.at_indicator(b':', false) {
                    self.pos += 1;
                } else {
                    let mk_span = if ktok.kind == NodeKind::Null {
                        RawSpan {
                            off: ktok.err_off as u32,
                            len: 0,
                            in_arena: false,
                        }
                    } else {
                        ktok.span
                    };
                    let null_id = self.build_null_node(mk_span, qoff);
                    self.tree.attach_unique_child(
                        map_id,
                        null_id,
                        (self.raw, &self.arena),
                        ktok.err_off,
                    )?;
                    continue;
                }
            } else {
                ktok = self.parse_key_scalar(map_indent, false)?;
                self.skip_inline_ws();
                if !self.at_indicator(b':', false) {
                    return Err(Error::new(
                        ErrorCode::InvalidSyntax,
                        self.abs_off(self.pos),
                        "expected ':' after YAML block mapping key",
                    ));
                }
                self.pos += 1;
            }

            if ktok.is_merge_key {
                self.collect_merge_sources(map_indent, false, depth + 1, &mut merges)?;
            } else {
                let mk_span = if ktok.kind == NodeKind::Null {
                    RawSpan {
                        off: ktok.err_off as u32,
                        len: 0,
                        in_arena: false,
                    }
                } else {
                    ktok.span
                };
                let val_id =
                    self.parse_mapping_value_after_colon(mk_span, map_indent, depth + 1)?;
                self.tree.attach_unique_child(
                    map_id,
                    val_id,
                    (self.raw, &self.arena),
                    ktok.err_off,
                )?;
            }
        }

        self.apply_merges(map_id, &merges, moff_abs)?;
        self.close_anchor(aid);
        Ok(map_id)
    }

    fn parse_mapping_value_after_colon(
        &mut self,
        key: RawSpan,
        map_indent: i32,
        depth: usize,
    ) -> Result<usize> {
        self.skip_inline_ws();
        let val_off = self.pos;
        if self.eof() || is_yaml_eol(self.peek(0)) || self.peek(0) == b'#' {
            self.consume_line_tail()?;
            let vc = self.advance_to_block_token(map_indent - 1)?;
            if vc < 0
                || vc < map_indent
                || (vc == 0 && self.at_doc_end_or_start())
                || (vc == map_indent && !self.at_indicator(b'-', false))
            {
                return Ok(self.build_null_node(key, val_off));
            }
            return self.parse_block_node(key, map_indent, true, depth);
        }
        self.parse_inline_or_nested_value(key, map_indent, depth)
    }

    fn enter_block_map_at(
        &mut self,
        key: RawSpan,
        parent_indent: i32,
        col: i32,
        depth: usize,
        props: &YamlProps,
    ) -> Result<usize> {
        if col > parent_indent {
            self.parse_block_mapping(key, col, depth, props)
        } else {
            Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "under-indented YAML block mapping",
            ))
        }
    }

    fn enter_block_seq_at(
        &mut self,
        key: RawSpan,
        ctx: (i32, bool),
        col: i32,
        depth: usize,
        props: &YamlProps,
    ) -> Result<usize> {
        let (parent_indent, allow_indentless_seq) = ctx;
        if col > parent_indent || (allow_indentless_seq && col == parent_indent) {
            self.parse_block_sequence(key, col, depth, props)
        } else {
            Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "under-indented YAML block sequence",
            ))
        }
    }

    fn parse_after_newline_props(
        &mut self,
        key: RawSpan,
        ctx: (i32, bool),
        depth: usize,
        props: &YamlProps,
        poff_local: usize,
    ) -> Result<usize> {
        let (parent_indent, allow_indentless_seq) = ctx;
        self.consume_line_tail()?;
        let nc = self.advance_to_block_token(parent_indent)?;
        if nc < 0 || nc <= parent_indent || (nc == 0 && self.at_doc_end_or_start()) {
            if nc == parent_indent && allow_indentless_seq && self.at_indicator(b'-', false) {
                return self.parse_block_sequence(key, nc, depth, props);
            }
            let ntok = self.make_empty_scalar(poff_local);
            return self.build_scalar_node(key, ntok, props, self.abs_off(poff_local));
        }
        self.parse_block_node_with_props(key, ctx, depth, props, poff_local)
    }

    fn parse_inline_or_nested_value(
        &mut self,
        key: RawSpan,
        parent_indent: i32,
        depth: usize,
    ) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML value nesting exceeds maximum depth",
            ));
        }
        self.skip_inline_ws();
        if self.peek(0) == b'*' {
            let id = self.build_alias_clone(key)?;
            self.finish_line("trailing characters after YAML alias")?;
            return Ok(id);
        }
        let poff_local = self.pos;
        let poff_abs = self.abs_off(poff_local);
        let props = self.parse_properties(false)?;
        self.skip_inline_ws();
        if self.eof() || is_yaml_eol(self.peek(0)) || self.peek(0) == b'#' {
            return self.parse_after_newline_props(
                key,
                (parent_indent, true),
                depth,
                &props,
                poff_local,
            );
        }
        if matches!(self.peek(0), b'[' | b'{') {
            let id = if self.peek(0) == b'[' {
                self.parse_flow_sequence(key, depth, &props)?
            } else {
                self.parse_flow_mapping(key, depth, &props)?
            };
            self.finish_line("trailing characters after YAML flow collection")?;
            return Ok(id);
        }
        let stok = if matches!(self.peek(0), b'|' | b'>') {
            self.parse_block_scalar(parent_indent)?
        } else {
            let s = self.parse_quoted_or_plain(parent_indent + 1, false, false)?;
            self.finish_line("trailing token after YAML scalar")?;
            s
        };
        self.build_scalar_node(key, stok, &props, poff_abs)
    }

    fn parse_block_node_with_props(
        &mut self,
        key: RawSpan,
        ctx: (i32, bool),
        depth: usize,
        props: &YamlProps,
        poff_local: usize,
    ) -> Result<usize> {
        let col = self.current_column();
        if self.at_indicator(b'-', false) {
            return self.enter_block_seq_at(key, ctx, col, depth, props);
        }
        if self.has_key_colon_ahead(false) {
            return self.enter_block_map_at(key, ctx.0, col, depth, props);
        }
        self.pos = poff_local;
        self.parse_inline_or_nested_value(key, ctx.0, depth)
    }

    fn parse_block_node(
        &mut self,
        key: RawSpan,
        parent_indent: i32,
        allow_indentless_seq: bool,
        depth: usize,
    ) -> Result<usize> {
        if depth > MAX_YAML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "YAML block node exceeds maximum depth",
            ));
        }
        let col = self.advance_to_block_token(parent_indent)?;
        if col < 0 || self.at_doc_end_or_start() {
            return Ok(self.build_null_node(key, self.pos));
        }
        let ctx = (parent_indent, allow_indentless_seq);
        if self.has_key_colon_ahead(false) {
            let empty_props = YamlProps::default();
            return self.enter_block_map_at(key, parent_indent, col, depth, &empty_props);
        }
        if self.peek(0) == b'*' {
            let aoff = self.pos;
            let _ = self.parse_alias_name()?;
            self.skip_inline_ws();
            let is_map_key = self.at_indicator(b':', false);
            self.pos = aoff;
            if is_map_key {
                let empty_props = YamlProps::default();
                return self.enter_block_map_at(key, parent_indent, col, depth, &empty_props);
            }
            let id = self.build_alias_clone(key)?;
            self.consume_line_tail()?;
            return Ok(id);
        }

        let saved = self.pos;
        let props = self.parse_properties(false)?;
        if props.anchor.is_empty() && props.tag.is_empty() {
            return self.parse_block_node_with_props(key, ctx, depth, &props, saved);
        }
        self.skip_inline_ws();
        if self.at_indicator(b':', false) || self.has_key_colon_ahead(false) {
            self.pos = saved;
            let empty_props = YamlProps::default();
            return self.enter_block_map_at(key, parent_indent, col, depth, &empty_props);
        }
        if self.eof() || is_yaml_eol(self.peek(0)) || self.peek(0) == b'#' {
            return self.parse_after_newline_props(key, ctx, depth, &props, saved);
        }
        if self.at_indicator(b'-', false) {
            return self.enter_block_seq_at(key, ctx, col, depth, &props);
        }
        self.pos = saved;
        self.parse_inline_or_nested_value(key, parent_indent, depth)
    }

    fn parse_stream(&mut self) -> Result<usize> {
        self.check_prolog()?;
        let col = self.advance_to_block_token(-1)?;
        let root_id = if col < 0 || self.eof() || self.at_doc_marker(b'.') {
            self.build_null_node(RawSpan::default(), self.pos)
        } else {
            self.parse_block_node(RawSpan::default(), -1, true, 0)?
        };
        self.finish_stream()?;
        Ok(root_id)
    }
}

/// Validates YAML 1.2.2 input without constructing a DOM tape.
pub fn validate_yaml(raw: &[u8]) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (sv, bom) = strip_utf8_bom(raw);
    let mut parser = YamlParser::new(raw, sv, bom);
    let _ = parser.parse_stream()?;
    Ok(())
}

/// Parses YAML 1.2.2 input into `doc` using 16-byte zero-copy spans.
pub fn parse_yaml_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (sv, bom) = strip_utf8_bom(raw);
    let mut parser = YamlParser::new(raw, sv, bom);
    let root_id = parser.parse_stream()?;
    doc.reset_for_input(raw, Format::Yaml, parser.tree.nodes.len() + 8);
    *doc.arena_mut() = parser.arena;
    parser.tree.emit_into(root_id, doc);
    Ok(())
}

fn needs_yaml_quote(s: &str) -> bool {
    let bytes = s.as_bytes();
    if bytes.is_empty()
        || bytes == b"-"
        || bytes == b"<<"
        || is_yaml_ws(bytes[0])
        || is_yaml_ws(bytes[bytes.len() - 1])
        || matches!(
            bytes[0],
            b'&' | b'*'
                | b'?'
                | b'|'
                | b'>'
                | b'\''
                | b'"'
                | b'%'
                | b'@'
                | b'`'
                | b'!'
                | b'['
                | b']'
                | b'{'
                | b'}'
                | b','
                | b'#'
        )
        || classify_yaml_core_scalar(bytes).0 != NodeKind::String
    {
        return true;
    }
    bytes.iter().any(|&b| {
        b < 0x20 || b == 0x7F || matches!(b, b':' | b'#' | b',' | b'[' | b']' | b'{' | b'}')
    })
}

fn write_yaml_scalar_str(s: &str, out: &mut String) {
    if needs_yaml_quote(s) {
        write_escaped_json_str(s, out);
    } else {
        out.push_str(s);
    }
}

fn write_yaml_leaf(node: Node<'_, '_>, out: &mut String) {
    match node.kind() {
        NodeKind::Null => out.push_str("null"),
        NodeKind::Bool => out.push_str(if node.as_bool() == Some(true) {
            "true"
        } else {
            "false"
        }),
        NodeKind::Int => {
            if let Some(iv) = node.as_i64() {
                use std::fmt::Write as _;
                let _ = write!(out, "{iv}");
            } else {
                out.push_str(node.text());
            }
        }
        NodeKind::Float => {
            if let Some(fv) = node.as_f64() {
                if fv.is_nan() {
                    out.push_str(".nan");
                } else if fv.is_infinite() {
                    out.push_str(if fv.is_sign_negative() {
                        "-.inf"
                    } else {
                        ".inf"
                    });
                } else {
                    use std::fmt::Write as _;
                    if fv.fract() == 0.0 && fv.abs() < 1e16 {
                        let _ = write!(out, "{fv:.1}");
                    } else {
                        let _ = write!(out, "{fv}");
                    }
                }
            } else {
                out.push_str(node.text());
            }
        }
        NodeKind::String => write_yaml_scalar_str(node.text(), out),
        _ => write_yaml_scalar_str(node.text(), out),
    }
}

fn write_yaml_indented(node: Node<'_, '_>, indent: usize, depth: usize, out: &mut String) {
    if depth > MAX_YAML_DEPTH {
        return;
    }
    let children: Vec<Node<'_, '_>> = node.children().collect();
    if children.is_empty() {
        for _ in 0..indent {
            out.push(' ');
        }
        match node.kind() {
            NodeKind::Object | NodeKind::Element => out.push_str("{}\n"),
            NodeKind::Array => out.push_str("[]\n"),
            _ => {
                write_yaml_leaf(node, out);
                out.push('\n');
            }
        }
        return;
    }
    if matches!(node.kind(), NodeKind::Object | NodeKind::Element) {
        for ch in children {
            for _ in 0..indent {
                out.push(' ');
            }
            write_yaml_scalar_str(ch.name(), out);
            if ch.kind() == NodeKind::Null {
                out.push_str(": null\n");
            } else if matches!(
                ch.kind(),
                NodeKind::Object | NodeKind::Array | NodeKind::Element
            ) {
                if ch.is_empty() {
                    out.push_str(if ch.kind() == NodeKind::Array {
                        ": []\n"
                    } else {
                        ": {}\n"
                    });
                } else {
                    out.push_str(":\n");
                    write_yaml_indented(ch, indent + 2, depth + 1, out);
                }
            } else {
                out.push_str(": ");
                write_yaml_leaf(ch, out);
                out.push('\n');
            }
        }
        return;
    }
    for ch in children {
        for _ in 0..indent {
            out.push(' ');
        }
        out.push('-');
        if matches!(
            ch.kind(),
            NodeKind::Object | NodeKind::Array | NodeKind::Element
        ) && !ch.is_empty()
        {
            out.push('\n');
            write_yaml_indented(ch, indent + 2, depth + 1, out);
        } else {
            out.push(' ');
            write_yaml_indented(ch, 0, depth + 1, out);
        }
    }
}

/// Serializes any [`Node`] subtree into canonical YAML 1.2.2 text.
#[inline]
pub fn write_node_yaml(node: Node<'_, '_>, out: &mut String) {
    write_yaml_indented(node, 0, 0, out);
}

/// Serializes a [`Document`] into canonical YAML 1.2.2 text.
#[inline]
pub fn write_doc_yaml(doc: &Document<'_>, out: &mut String) {
    if let Some(root) = doc.root() {
        write_node_yaml(root, out);
    }
}
