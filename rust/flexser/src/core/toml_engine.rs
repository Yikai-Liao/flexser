// SPDX-License-Identifier: MIT

//! Shared TOML v1.0.0 table-staging and single-pass lexical engine lowering onto the 16-byte
//! zero-copy [`Document`] tape (`Format::Toml`).

use crate::core::brace_engine::write_escaped_json_str;
use crate::core::error::{Error, ErrorCode, Result};
use crate::core::escape::decode_unicode_scalar_hex;
use crate::core::simd_scan::{strip_utf8_bom, validate_utf8_at};
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode, hash_key_bytes};

/// Maximum dotted-key and nested container depth in TOML v1.0.0 documents, synchronized with C++.
pub const MAX_TOML_DEPTH: usize = 256;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum TableState {
    Value,
    Implicit,
    Header,
    Dotted,
    Inline,
    ArrayOfTables,
}

#[derive(Clone, Copy, Default)]
struct ChildSlot {
    hash: u64,
    child_plus_one: u32,
}

struct StagingNode {
    kind: NodeKind,
    state: TableState,
    scope_epoch: u32,
    key: RawSpan,
    val: RawSpan,
    bool_val: bool,
    children: Vec<usize>,
    index: Vec<ChildSlot>,
}

struct TomlStagingTree {
    nodes: Vec<StagingNode>,
}

impl TomlStagingTree {
    fn new() -> Self {
        let mut nodes = Vec::with_capacity(32);
        nodes.push(StagingNode {
            kind: NodeKind::Object,
            state: TableState::Header,
            scope_epoch: 0,
            key: RawSpan::default(),
            val: RawSpan::default(),
            bool_val: false,
            children: Vec::new(),
            index: Vec::new(),
        });
        Self { nodes }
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

    fn lookup_child(
        &self,
        parent: usize,
        target: &[u8],
        hash: u64,
        raw: &[u8],
        arena: &[u8],
    ) -> Option<usize> {
        let pnode = &self.nodes[parent];
        if pnode.index.is_empty() {
            for &cid in &pnode.children {
                if Self::resolve_bytes(raw, arena, self.nodes[cid].key) == target {
                    return Some(cid);
                }
            }
            return None;
        }
        let mask = pnode.index.len() - 1;
        let mut slot = (hash as usize) & mask;
        loop {
            let entry = pnode.index[slot];
            if entry.child_plus_one == 0 {
                return None;
            }
            let cid = (entry.child_plus_one - 1) as usize;
            if entry.hash == hash && Self::resolve_bytes(raw, arena, self.nodes[cid].key) == target
            {
                return Some(cid);
            }
            slot = (slot + 1) & mask;
        }
    }

    fn insert_child(
        &mut self,
        parent: usize,
        child_id: usize,
        hash: u64,
        raw: &[u8],
        arena: &[u8],
    ) {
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
            let mask = cur_cap - 1;
            let mut s = (hash as usize) & mask;
            while self.nodes[parent].index[s].child_plus_one != 0 {
                s = (s + 1) & mask;
            }
            self.nodes[parent].index[s] = ChildSlot {
                hash,
                child_plus_one: (child_id as u32) + 1,
            };
        }
    }

    fn push_raw_node(
        &mut self,
        kind: NodeKind,
        state: TableState,
        scope_epoch: u32,
        key: RawSpan,
        val: RawSpan,
        bool_val: bool,
    ) -> usize {
        let id = self.nodes.len();
        self.nodes.push(StagingNode {
            kind,
            state,
            scope_epoch,
            key,
            val,
            bool_val,
            children: Vec::new(),
            index: Vec::new(),
        });
        id
    }

    fn freeze_inline_subtree(&mut self, root_id: usize) {
        let mut stack = vec![root_id];
        while let Some(id) = stack.pop() {
            if self.nodes[id].kind == NodeKind::Object {
                self.nodes[id].state = TableState::Inline;
            }
            for &cid in &self.nodes[id].children {
                stack.push(cid);
            }
        }
    }

    fn open_table(
        &mut self,
        parent: usize,
        key: RawSpan,
        requested: TableState,
        scope_epoch: u32,
        backing: (&[u8], &[u8]),
        err_off: usize,
    ) -> Result<usize> {
        let (raw, arena) = backing;
        let target = Self::resolve_bytes(raw, arena, key);
        let h = hash_key_bytes(target);
        let want_kind = if requested == TableState::ArrayOfTables {
            NodeKind::Array
        } else {
            NodeKind::Object
        };
        let Some(cid) = self.lookup_child(parent, target, h, raw, arena) else {
            let cid = self.push_raw_node(
                want_kind,
                requested,
                scope_epoch,
                key,
                RawSpan::default(),
                false,
            );
            self.insert_child(parent, cid, h, raw, arena);
            return Ok(cid);
        };

        let cur_state = self.nodes[cid].state;
        let cur_kind = self.nodes[cid].kind;
        let cur_epoch = self.nodes[cid].scope_epoch;
        match requested {
            TableState::Implicit => {
                if cur_state == TableState::ArrayOfTables {
                    return self.nodes[cid].children.last().copied().ok_or_else(|| {
                        Error::new(ErrorCode::InvalidSyntax, err_off, "empty array of tables")
                    });
                }
                if cur_kind == NodeKind::Object && cur_state != TableState::Inline {
                    return Ok(cid);
                }
            }
            TableState::ArrayOfTables => {
                if cur_state == TableState::ArrayOfTables {
                    return Ok(cid);
                }
            }
            TableState::Header => {
                if cur_state == TableState::Implicit {
                    self.nodes[cid].state = TableState::Header;
                    self.nodes[cid].scope_epoch = scope_epoch;
                    return Ok(cid);
                }
            }
            TableState::Dotted => {
                if cur_state == TableState::Dotted && cur_epoch == scope_epoch {
                    return Ok(cid);
                }
            }
            TableState::Value | TableState::Inline => {}
        }
        Err(Error::new(
            ErrorCode::InvalidSyntax,
            err_off,
            "conflicting or redefined TOML 1.0 table or key",
        ))
    }

    fn ensure_unused_key(
        &self,
        parent: usize,
        key: RawSpan,
        backing: (&[u8], &[u8]),
        err_off: usize,
    ) -> Result<u64> {
        let (raw, arena) = backing;
        let target = Self::resolve_bytes(raw, arena, key);
        let h = hash_key_bytes(target);
        if self.lookup_child(parent, target, h, raw, arena).is_some() {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                err_off,
                "duplicate TOML 1.0 key",
            ));
        }
        Ok(h)
    }

    fn emit_into(&self, doc: &mut Document<'_>) {
        enum Frame {
            Enter { staging_id: usize, tape_parent: u32 },
            Close { tape_idx: u32 },
        }
        let mut stack = Vec::with_capacity(32);
        stack.push(Frame::Enter {
            staging_id: 0,
            tape_parent: TapeNode::NULL_IDX,
        });
        while let Some(frame) = stack.pop() {
            match frame {
                Frame::Close { tape_idx } => doc.close_container(tape_idx),
                Frame::Enter {
                    staging_id,
                    tape_parent,
                } => {
                    let node = &self.nodes[staging_id];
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
                                    staging_id: cid,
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
const fn is_toml_bare_key_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_' || b == b'-'
}

#[inline]
const fn is_toml_forbidden_ctrl(b: u8) -> bool {
    (b < 0x20 && b != b'\t') || b == 0x7F
}

#[inline]
const fn is_toml_val_delim(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\r' | b'\n' | b'#' | b',' | b']' | b'}')
}

#[inline]
fn parse_fixed_digits(bytes: &[u8]) -> Option<u32> {
    let mut n = 0u32;
    for &b in bytes {
        if !b.is_ascii_digit() {
            return None;
        }
        n = n * 10 + (b - b'0') as u32;
    }
    Some(n)
}

#[inline]
fn is_valid_ymd_date(bytes: &[u8]) -> bool {
    if bytes.len() < 10 || bytes[4] != b'-' || bytes[7] != b'-' {
        return false;
    }
    let (Some(y), Some(m), Some(d)) = (
        parse_fixed_digits(&bytes[0..4]),
        parse_fixed_digits(&bytes[5..7]),
        parse_fixed_digits(&bytes[8..10]),
    ) else {
        return false;
    };
    const DAYS: [u32; 12] = [31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
    if !(1..=12).contains(&m) || d == 0 {
        return false;
    }
    let leap = y.is_multiple_of(4) && (!y.is_multiple_of(100) || y.is_multiple_of(400));
    let max_d = DAYS[(m - 1) as usize] + u32::from(m == 2 && leap);
    d <= max_d
}

#[inline]
fn match_hms_time_prefix(bytes: &[u8]) -> usize {
    if bytes.len() < 8 || bytes[2] != b':' || bytes[5] != b':' {
        return 0;
    }
    let (Some(h), Some(m), Some(sec)) = (
        parse_fixed_digits(&bytes[0..2]),
        parse_fixed_digits(&bytes[3..5]),
        parse_fixed_digits(&bytes[6..8]),
    ) else {
        return 0;
    };
    if h > 23 || m > 59 || sec > 59 {
        return 0;
    }
    let mut len = 8usize;
    if len < bytes.len() && bytes[len] == b'.' {
        len += 1;
        while len < bytes.len() && bytes[len].is_ascii_digit() {
            len += 1;
        }
        if len == 9 {
            return 0;
        }
    }
    len
}

fn classify_rfc3339_temporal(bytes: &[u8]) -> Option<NodeKind> {
    if !is_valid_ymd_date(bytes) {
        return (!bytes.is_empty() && match_hms_time_prefix(bytes) == bytes.len())
            .then_some(NodeKind::Time);
    }
    if bytes.len() == 10 {
        return Some(NodeKind::Date);
    }
    if !matches!(bytes[10], b' ' | b't' | b'T') {
        return None;
    }
    let rest = &bytes[11..];
    let tlen = match_hms_time_prefix(rest);
    if tlen == 0 {
        return None;
    }
    let tz = &rest[tlen..];
    if tz.is_empty() {
        return Some(NodeKind::LocalDateTime);
    }
    if matches!(tz, b"Z" | b"z") {
        return Some(NodeKind::OffsetDateTime);
    }
    if tz.len() != 6 || !matches!(tz[0], b'+' | b'-') || tz[3] != b':' {
        return None;
    }
    let (Some(oh), Some(om)) = (parse_fixed_digits(&tz[1..3]), parse_fixed_digits(&tz[4..6]))
    else {
        return None;
    };
    (oh <= 23 && om <= 59).then_some(NodeKind::OffsetDateTime)
}

#[inline]
fn validate_underscore_digits(bytes: &[u8], radix: u32) -> bool {
    if bytes.is_empty() {
        return false;
    }
    let mut prev_digit = false;
    for &b in bytes {
        if b == b'_' {
            if !prev_digit {
                return false;
            }
            prev_digit = false;
            continue;
        }
        let nib = match b {
            b'0'..=b'9' => (b - b'0') as u32,
            b'a'..=b'f' => (b - b'a' + 10) as u32,
            b'A'..=b'F' => (b - b'A' + 10) as u32,
            _ => return false,
        };
        if nib >= radix {
            return false;
        }
        prev_digit = true;
    }
    prev_digit
}

fn classify_toml_number(bytes: &[u8]) -> Option<NodeKind> {
    if bytes.is_empty() {
        return None;
    }
    if bytes.len() > 2 && bytes[0] == b'0' && matches!(bytes[1], b'x' | b'o' | b'b') {
        let radix = match bytes[1] {
            b'x' => 16,
            b'o' => 8,
            _ => 2,
        };
        if !validate_underscore_digits(&bytes[2..], radix) {
            return None;
        }
        let mut acc = 0u64;
        for &b in &bytes[2..] {
            if b == b'_' {
                continue;
            }
            let nib = match b {
                b'0'..=b'9' => (b - b'0') as u64,
                b'a'..=b'f' => (b - b'a' + 10) as u64,
                _ => (b - b'A' + 10) as u64,
            };
            acc = acc.checked_mul(radix as u64)?.checked_add(nib)?;
        }
        return (acc <= i64::MAX as u64).then_some(NodeKind::Int);
    }

    let (neg, mag) = match bytes[0] {
        b'-' => (true, &bytes[1..]),
        b'+' => (false, &bytes[1..]),
        _ => (false, bytes),
    };
    if mag.is_empty() {
        return None;
    }
    if mag == b"inf" || mag == b"nan" {
        return Some(NodeKind::Float);
    }

    let dot_pos = mag.iter().position(|&b| b == b'.');
    let exp_pos = mag.iter().position(|&b| matches!(b, b'e' | b'E'));
    if let (Some(dp), Some(ep)) = (dot_pos, exp_pos)
        && ep < dp
    {
        return None;
    }

    let int_end = dot_pos.or(exp_pos).unwrap_or(mag.len());
    let int_part = &mag[..int_end];
    if int_part.is_empty()
        || (int_part.len() > 1 && int_part[0] == b'0')
        || !validate_underscore_digits(int_part, 10)
    {
        return None;
    }

    if dot_pos.is_none() && exp_pos.is_none() {
        let mut acc = 0u64;
        for &b in int_part {
            if b == b'_' {
                continue;
            }
            acc = acc.checked_mul(10)?.checked_add((b - b'0') as u64)?;
        }
        let limit = if neg {
            (i64::MAX as u64) + 1
        } else {
            i64::MAX as u64
        };
        return (acc <= limit).then_some(NodeKind::Int);
    }

    if let Some(dp) = dot_pos {
        let frac_end = exp_pos.unwrap_or(mag.len());
        let frac_part = &mag[dp + 1..frac_end];
        if !validate_underscore_digits(frac_part, 10) {
            return None;
        }
    }
    if let Some(ep) = exp_pos {
        let mut exp_part = &mag[ep + 1..];
        if !exp_part.is_empty() && matches!(exp_part[0], b'+' | b'-') {
            exp_part = &exp_part[1..];
        }
        if !validate_underscore_digits(exp_part, 10) {
            return None;
        }
    }
    Some(NodeKind::Float)
}

struct TomlParser<'a> {
    raw: &'a [u8],
    src: &'a [u8],
    bom: usize,
    pos: usize,
    arena: Vec<u8>,
    tree: TomlStagingTree,
    current_table: usize,
    scope_epoch: u32,
}

impl<'a> TomlParser<'a> {
    fn new(raw: &'a [u8], src: &'a [u8], bom: usize) -> Self {
        Self {
            raw,
            src,
            bom,
            pos: 0,
            arena: Vec::new(),
            tree: TomlStagingTree::new(),
            current_table: 0,
            scope_epoch: 0,
        }
    }

    #[inline]
    fn abs_off(&self, local: usize) -> usize {
        self.bom + local
    }

    #[inline]
    fn skip_spaces(&mut self) {
        while self.pos < self.src.len() && matches!(self.src[self.pos], b' ' | b'\t') {
            self.pos += 1;
        }
    }

    #[inline]
    fn consume_newline(&mut self) -> Result<bool> {
        if self.pos >= self.src.len() {
            return Ok(false);
        }
        if self.src[self.pos] == b'\n' {
            self.pos += 1;
            return Ok(true);
        }
        if self.src[self.pos] == b'\r' {
            if self.pos + 1 < self.src.len() && self.src[self.pos + 1] == b'\n' {
                self.pos += 2;
                return Ok(true);
            }
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "bare CR without LF is forbidden in TOML 1.0",
            ));
        }
        Ok(false)
    }

    fn skip_comment(&mut self) -> Result<()> {
        if self.pos >= self.src.len() || self.src[self.pos] != b'#' {
            return Ok(());
        }
        self.pos += 1;
        let start = self.pos;
        while self.pos < self.src.len() {
            let b = self.src[self.pos];
            if b == b'\n' {
                break;
            }
            if b == b'\r' {
                if self.pos + 1 < self.src.len() && self.src[self.pos + 1] == b'\n' {
                    break;
                }
                let _ = validate_utf8_at(&self.src[start..self.pos], self.abs_off(start))?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "bare CR inside TOML comment",
                ));
            }
            if is_toml_forbidden_ctrl(b) {
                let _ = validate_utf8_at(&self.src[start..self.pos], self.abs_off(start))?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "forbidden control character in TOML comment",
                ));
            }
            self.pos += 1;
        }
        let _ = validate_utf8_at(&self.src[start..self.pos], self.abs_off(start))?;
        Ok(())
    }

    fn skip_blank_and_comments(&mut self) -> Result<()> {
        while self.pos < self.src.len() {
            match self.src[self.pos] {
                b' ' | b'\t' | b'\n' => self.pos += 1,
                b'\r' => {
                    let _ = self.consume_newline()?;
                }
                b'#' => self.skip_comment()?,
                _ => break,
            }
        }
        Ok(())
    }

    fn expect_end_of_statement(&mut self) -> Result<()> {
        self.skip_spaces();
        if self.pos < self.src.len() && self.src[self.pos] == b'#' {
            self.skip_comment()?;
        }
        if self.pos >= self.src.len() || self.consume_newline()? {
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
                "expected newline or EOF after TOML statement",
            ))
        }
    }

    fn read_escape(&mut self, out: &mut Vec<u8>, multiline: bool, esc_off: usize) -> Result<()> {
        if self.pos >= self.src.len() {
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                self.abs_off(esc_off),
                "unterminated escape in TOML string",
            ));
        }
        if multiline && matches!(self.src[self.pos], b' ' | b'\t' | b'\n' | b'\r') {
            self.skip_spaces();
            if !self.consume_newline()? {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    self.abs_off(self.pos),
                    "expected newline after line-ending backslash in multiline TOML string",
                ));
            }
            loop {
                self.skip_spaces();
                if !self.consume_newline()? {
                    break;
                }
            }
            return Ok(());
        }
        let c = self.src[self.pos];
        self.pos += 1;
        match c {
            b'b' => out.push(0x08),
            b't' => out.push(b'\t'),
            b'n' => out.push(b'\n'),
            b'f' => out.push(0x0C),
            b'r' => out.push(b'\r'),
            b'"' => out.push(b'"'),
            b'\\' => out.push(b'\\'),
            b'u' | b'U' => {
                let digits = if c == b'u' { 4 } else { 8 };
                let mut utf8_buf = [0u8; 4];
                let enc = decode_unicode_scalar_hex(
                    &self.src[self.pos..],
                    digits,
                    self.abs_off(self.pos),
                    self.abs_off(esc_off),
                    &mut utf8_buf,
                )?;
                self.pos += digits;
                out.extend_from_slice(enc);
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    self.abs_off(esc_off),
                    "unknown escape sequence in TOML basic string",
                ));
            }
        }
        Ok(())
    }

    fn read_string(&mut self, allow_multiline: bool) -> Result<RawSpan> {
        let open_pos = self.pos;
        let quote = self.src[self.pos];
        let basic = quote == b'"';
        self.pos += 1;
        let multiline = allow_multiline
            && self.pos + 2 <= self.src.len()
            && self.src[self.pos] == quote
            && self.src[self.pos + 1] == quote;
        if multiline {
            self.pos += 2;
            let _ = self.consume_newline()?;
        }

        let first = self.pos;
        let mut chunk = first;
        let mut decoded = Vec::new();
        let mut changed = false;

        while self.pos < self.src.len() {
            let b = self.src[self.pos];
            if b == quote {
                if !multiline
                    || (self.pos + 3 <= self.src.len()
                        && self.src[self.pos + 1] == quote
                        && self.src[self.pos + 2] == quote)
                {
                    let mut extra = 0usize;
                    while multiline
                        && extra < 2
                        && self.pos + 3 + extra < self.src.len()
                        && self.src[self.pos + 3 + extra] == quote
                    {
                        extra += 1;
                    }
                    let content_end = self.pos + extra;
                    let _ = validate_utf8_at(&self.src[chunk..content_end], self.abs_off(chunk))?;
                    self.pos = content_end + if multiline { 3 } else { 1 };
                    if changed {
                        decoded.extend_from_slice(&self.src[chunk..content_end]);
                        let aoff = self.arena.len() as u32;
                        let alen = decoded.len() as u32;
                        self.arena.extend_from_slice(&decoded);
                        return Ok(RawSpan {
                            off: aoff,
                            len: alen,
                            in_arena: true,
                        });
                    }
                    return Ok(RawSpan {
                        off: self.abs_off(first) as u32,
                        len: (content_end - first) as u32,
                        in_arena: false,
                    });
                }
                self.pos += 1;
                continue;
            }
            if b == b'\\' && basic {
                let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                decoded.extend_from_slice(&self.src[chunk..self.pos]);
                let esc_off = self.pos;
                self.pos += 1;
                self.read_escape(&mut decoded, multiline, esc_off)?;
                chunk = self.pos;
                changed = true;
                continue;
            }
            if b == b'\r' {
                let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                if multiline && self.pos + 1 < self.src.len() && self.src[self.pos + 1] == b'\n' {
                    decoded.extend_from_slice(&self.src[chunk..self.pos]);
                    decoded.push(b'\n');
                    self.pos += 2;
                    chunk = self.pos;
                    changed = true;
                    continue;
                }
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "invalid CR in TOML string",
                ));
            }
            if b == b'\n' {
                if !multiline {
                    let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                    return Err(Error::new(
                        ErrorCode::UnclosedQuote,
                        self.abs_off(open_pos),
                        "newline inside single-line TOML string",
                    ));
                }
                self.pos += 1;
                continue;
            }
            if is_toml_forbidden_ctrl(b) {
                let _ = validate_utf8_at(&self.src[chunk..self.pos], self.abs_off(chunk))?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "forbidden control character in TOML string",
                ));
            }
            self.pos += 1;
        }
        let _ = validate_utf8_at(&self.src[chunk..], self.abs_off(chunk))?;
        Err(Error::new(
            ErrorCode::UnclosedQuote,
            self.abs_off(open_pos),
            "unclosed TOML string literal",
        ))
    }

    fn read_key(&mut self) -> Result<RawSpan> {
        if self.pos >= self.src.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                self.abs_off(self.pos),
                "unexpected EOF expecting TOML key",
            ));
        }
        let b = self.src[self.pos];
        let span = if matches!(b, b'"' | b'\'') {
            self.read_string(false)?
        } else {
            let start = self.pos;
            while self.pos < self.src.len() && is_toml_bare_key_byte(self.src[self.pos]) {
                self.pos += 1;
            }
            if self.pos == start {
                if b >= 0x80 {
                    let _ = validate_utf8_at(
                        &self.src[start..(start + 4).min(self.src.len())],
                        self.abs_off(start),
                    )?;
                }
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(start),
                    "invalid or empty TOML bare key",
                ));
            }
            RawSpan {
                off: self.abs_off(start) as u32,
                len: (self.pos - start) as u32,
                in_arena: false,
            }
        };
        self.skip_spaces();
        Ok(span)
    }

    fn walk_dotted(
        &mut self,
        mut parent: usize,
        intermediate: TableState,
        mut depth: usize,
    ) -> Result<(usize, RawSpan, usize)> {
        depth += 1;
        if depth > MAX_TOML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "TOML dotted key exceeds maximum depth",
            ));
        }
        let mut key = self.read_key()?;
        while self.pos < self.src.len() && self.src[self.pos] == b'.' {
            let dot_off = self.abs_off(self.pos);
            self.pos += 1;
            depth += 1;
            if depth > MAX_TOML_DEPTH {
                return Err(Error::new(
                    ErrorCode::DepthLimitExceeded,
                    dot_off,
                    "TOML dotted key exceeds maximum depth",
                ));
            }
            parent = self.tree.open_table(
                parent,
                key,
                intermediate,
                self.scope_epoch,
                (self.raw, &self.arena),
                dot_off,
            )?;
            self.skip_spaces();
            key = self.read_key()?;
        }
        Ok((parent, key, depth))
    }

    fn parse_header(&mut self, is_aot: bool) -> Result<()> {
        self.scope_epoch = self.scope_epoch.wrapping_add(1);
        self.skip_spaces();
        let hdr_off = self.abs_off(self.pos);
        let (parent, key, _) = self.walk_dotted(0, TableState::Implicit, 0)?;
        if self.pos >= self.src.len() || self.src[self.pos] != b']' {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "expected closing ']' in TOML table header",
            ));
        }
        self.pos += 1;
        if is_aot {
            if self.pos >= self.src.len() || self.src[self.pos] != b']' {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    self.abs_off(self.pos),
                    "expected second ']' in TOML array-of-tables header",
                ));
            }
            self.pos += 1;
            let arr_id = self.tree.open_table(
                parent,
                key,
                TableState::ArrayOfTables,
                self.scope_epoch,
                (self.raw, &self.arena),
                hdr_off,
            )?;
            let elem_id = self.tree.push_raw_node(
                NodeKind::Object,
                TableState::Header,
                self.scope_epoch,
                RawSpan::default(),
                RawSpan::default(),
                false,
            );
            self.tree
                .insert_child(arr_id, elem_id, 0, self.raw, &self.arena);
            self.current_table = elem_id;
        } else {
            self.current_table = self.tree.open_table(
                parent,
                key,
                TableState::Header,
                self.scope_epoch,
                (self.raw, &self.arena),
                hdr_off,
            )?;
        }
        Ok(())
    }

    fn read_unquoted_scalar(&mut self) -> Result<(NodeKind, RawSpan, bool)> {
        let start = self.pos;
        while self.pos < self.src.len() && !is_toml_val_delim(self.src[self.pos]) {
            self.pos += 1;
        }
        if self.pos - start == 10
            && self.src.len() - self.pos >= 4
            && self.src[self.pos] == b' '
            && self.src[self.pos + 3] == b':'
            && is_valid_ymd_date(&self.src[start..start + 10])
        {
            self.pos += 1;
            while self.pos < self.src.len() && !is_toml_val_delim(self.src[self.pos]) {
                self.pos += 1;
            }
        }
        if self.pos == start {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(start),
                "expected TOML scalar value",
            ));
        }
        let tok = &self.src[start..self.pos];
        let _ = validate_utf8_at(tok, self.abs_off(start))?;
        let span = RawSpan {
            off: self.abs_off(start) as u32,
            len: tok.len() as u32,
            in_arena: false,
        };
        if tok == b"true" {
            return Ok((NodeKind::Bool, RawSpan::default(), true));
        }
        if tok == b"false" {
            return Ok((NodeKind::Bool, RawSpan::default(), false));
        }
        if let Some(tkind) = classify_rfc3339_temporal(tok) {
            return Ok((tkind, span, false));
        }
        if let Some(nkind) = classify_toml_number(tok) {
            return Ok((nkind, span, false));
        }
        Err(Error::new(
            ErrorCode::InvalidSyntax,
            self.abs_off(start),
            "invalid TOML 1.0 literal, number, or RFC 3339 date-time",
        ))
    }

    fn parse_assignment(&mut self, table_parent: usize, depth: usize) -> Result<()> {
        let key_off = self.abs_off(self.pos);
        let (parent, key, next_depth) =
            self.walk_dotted(table_parent, TableState::Dotted, depth)?;
        if self.pos >= self.src.len() || self.src[self.pos] != b'=' {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                self.abs_off(self.pos),
                "expected '=' after TOML key",
            ));
        }
        self.pos += 1;
        let hash = self
            .tree
            .ensure_unused_key(parent, key, (self.raw, &self.arena), key_off)?;
        self.parse_value(parent, key, hash, next_depth)
    }

    fn parse_value(
        &mut self,
        parent: usize,
        key: RawSpan,
        key_hash: u64,
        depth: usize,
    ) -> Result<()> {
        if depth > MAX_TOML_DEPTH {
            return Err(Error::new(
                ErrorCode::DepthLimitExceeded,
                self.abs_off(self.pos),
                "TOML value nesting exceeds maximum depth",
            ));
        }
        self.skip_spaces();
        if self.pos >= self.src.len() {
            return Err(Error::new(
                ErrorCode::UnexpectedEof,
                self.abs_off(self.pos),
                "unexpected EOF expecting TOML value",
            ));
        }
        match self.src[self.pos] {
            b'"' | b'\'' => {
                let vspan = self.read_string(true)?;
                let id = self.tree.push_raw_node(
                    NodeKind::String,
                    TableState::Value,
                    self.scope_epoch,
                    key,
                    vspan,
                    false,
                );
                self.tree
                    .insert_child(parent, id, key_hash, self.raw, &self.arena);
                Ok(())
            }
            b'[' => {
                self.pos += 1;
                let arr_id = self.tree.push_raw_node(
                    NodeKind::Array,
                    TableState::Value,
                    self.scope_epoch,
                    key,
                    RawSpan::default(),
                    false,
                );
                self.tree
                    .insert_child(parent, arr_id, key_hash, self.raw, &self.arena);
                self.skip_blank_and_comments()?;
                while self.pos < self.src.len() && self.src[self.pos] != b']' {
                    self.parse_value(arr_id, RawSpan::default(), 0, depth + 1)?;
                    self.skip_blank_and_comments()?;
                    if self.pos < self.src.len() && self.src[self.pos] == b']' {
                        break;
                    }
                    if self.pos >= self.src.len() || self.src[self.pos] != b',' {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            self.abs_off(self.pos),
                            "expected ',' or ']' in TOML array",
                        ));
                    }
                    self.pos += 1;
                    self.skip_blank_and_comments()?;
                }
                if self.pos >= self.src.len() || self.src[self.pos] != b']' {
                    return Err(Error::new(
                        ErrorCode::UnexpectedEof,
                        self.abs_off(self.pos),
                        "unclosed '[' in TOML array",
                    ));
                }
                self.pos += 1;
                Ok(())
            }
            b'{' => {
                self.pos += 1;
                let prev_epoch = self.scope_epoch;
                self.scope_epoch = self.scope_epoch.wrapping_add(1);
                let tbl_id = self.tree.push_raw_node(
                    NodeKind::Object,
                    TableState::Inline,
                    self.scope_epoch,
                    key,
                    RawSpan::default(),
                    false,
                );
                self.tree
                    .insert_child(parent, tbl_id, key_hash, self.raw, &self.arena);
                self.skip_spaces();
                if self.pos < self.src.len() && self.src[self.pos] == b'}' {
                    self.pos += 1;
                    self.scope_epoch = prev_epoch;
                    return Ok(());
                }
                loop {
                    self.parse_assignment(tbl_id, depth)?;
                    self.skip_spaces();
                    if self.pos < self.src.len() && self.src[self.pos] == b'}' {
                        self.pos += 1;
                        self.tree.freeze_inline_subtree(tbl_id);
                        self.scope_epoch = prev_epoch;
                        return Ok(());
                    }
                    if self.pos >= self.src.len() || self.src[self.pos] != b',' {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            self.abs_off(self.pos),
                            "expected ',' or '}' in single-line TOML 1.0 inline table",
                        ));
                    }
                    self.pos += 1;
                    self.skip_spaces();
                    if self.pos < self.src.len() && self.src[self.pos] == b'}' {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            self.abs_off(self.pos),
                            "trailing comma is forbidden in TOML 1.0 inline table",
                        ));
                    }
                }
            }
            _ => {
                let (kind, vspan, bval) = self.read_unquoted_scalar()?;
                let id = self.tree.push_raw_node(
                    kind,
                    TableState::Value,
                    self.scope_epoch,
                    key,
                    vspan,
                    bval,
                );
                self.tree
                    .insert_child(parent, id, key_hash, self.raw, &self.arena);
                Ok(())
            }
        }
    }

    fn parse_all(&mut self) -> Result<()> {
        loop {
            self.skip_blank_and_comments()?;
            if self.pos >= self.src.len() {
                break;
            }
            if self.src[self.pos] == b'[' {
                self.pos += 1;
                let is_aot = self.pos < self.src.len() && self.src[self.pos] == b'[';
                if is_aot {
                    self.pos += 1;
                }
                self.parse_header(is_aot)?;
            } else {
                self.parse_assignment(self.current_table, 0)?;
            }
            self.expect_end_of_statement()?;
        }
        Ok(())
    }
}

fn check_utf16_bom(raw: &[u8]) -> Result<()> {
    if raw.len() >= 2 && matches!((raw[0], raw[1]), (0xFF, 0xFE) | (0xFE, 0xFF)) {
        return Err(Error::new(
            ErrorCode::InvalidUtf8,
            0,
            "UTF-16 BOM is not supported in TOML 1.0",
        ));
    }
    Ok(())
}

/// Validates TOML v1.0.0 input without building a DOM tape.
pub fn validate_toml(raw: &[u8]) -> Result<()> {
    Document::check_input_size(raw.len())?;
    check_utf16_bom(raw)?;
    let (sv, bom) = strip_utf8_bom(raw);
    let mut parser = TomlParser::new(raw, sv, bom);
    parser.parse_all()
}

/// Parses TOML v1.0.0 input into `doc` using 16-byte zero-copy spans.
pub fn parse_toml_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    Document::check_input_size(raw.len())?;
    check_utf16_bom(raw)?;
    let (sv, bom) = strip_utf8_bom(raw);
    let mut parser = TomlParser::new(raw, sv, bom);
    parser.parse_all()?;
    doc.reset_for_input(raw, Format::Toml, parser.tree.nodes.len() + 8);
    *doc.arena_mut() = parser.arena;
    parser.tree.emit_into(doc);
    Ok(())
}

#[inline]
fn format_toml_key(key: &str, out: &mut String) {
    if !key.is_empty() && key.bytes().all(is_toml_bare_key_byte) {
        out.push_str(key);
    } else {
        write_toml_quoted_str(key, out);
    }
}

fn write_toml_quoted_str(s: &str, out: &mut String) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\t' => out.push_str("\\t"),
            '\n' => out.push_str("\\n"),
            '\x0C' => out.push_str("\\f"),
            '\r' => out.push_str("\\r"),
            c if (c as u32) < 0x20 || (c as u32) == 0x7F => {
                use std::fmt::Write as _;
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

fn write_toml_inline_value(node: Node<'_, '_>, out: &mut String, depth: usize) {
    if depth > MAX_TOML_DEPTH {
        return;
    }
    match node.kind() {
        NodeKind::Null => {}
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
                    out.push_str("nan");
                } else if fv.is_infinite() {
                    out.push_str(if fv.is_sign_negative() { "-inf" } else { "inf" });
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
        NodeKind::String => write_toml_quoted_str(node.text(), out),
        NodeKind::Date | NodeKind::Time | NodeKind::LocalDateTime | NodeKind::OffsetDateTime => {
            out.push_str(node.text());
        }
        NodeKind::Array => {
            out.push('[');
            let mut first = true;
            for ch in node.children() {
                if ch.kind() == NodeKind::Null {
                    continue;
                }
                if !first {
                    out.push_str(", ");
                }
                first = false;
                write_toml_inline_value(ch, out, depth + 1);
            }
            out.push(']');
        }
        NodeKind::Object | NodeKind::Element => {
            out.push('{');
            let mut first = true;
            for ch in node.children() {
                if ch.kind() == NodeKind::Null {
                    continue;
                }
                if !first {
                    out.push_str(", ");
                }
                first = false;
                format_toml_key(ch.name(), out);
                out.push_str(" = ");
                write_toml_inline_value(ch, out, depth + 1);
            }
            out.push('}');
        }
        _ => write_toml_quoted_str(node.text(), out),
    }
}

/// Serializes a [`Node`] table subtree into TOML v1.0.0 text using an explicit section stack.
pub fn write_node_toml<'doc, 'a>(root: Node<'doc, 'a>, out: &mut String) {
    if !matches!(root.kind(), NodeKind::Object | NodeKind::Element) {
        write_toml_inline_value(root, out, 0);
        if !out.is_empty() {
            out.push('\n');
        }
        return;
    }
    let mut stack: Vec<(Node<'doc, 'a>, String, usize)> = vec![(root, String::new(), 0)];
    while let Some((obj, prefix, depth)) = stack.pop() {
        if depth > MAX_TOML_DEPTH {
            continue;
        }
        if !prefix.is_empty() {
            if !out.is_empty() {
                out.push('\n');
            }
            out.push('[');
            out.push_str(&prefix);
            out.push_str("]\n");
        }
        let mut subtables = Vec::new();
        for ch in obj.children() {
            if ch.kind() == NodeKind::Null {
                continue;
            }
            if ch.kind() == NodeKind::Object {
                let mut sub = prefix.clone();
                if !sub.is_empty() {
                    sub.push('.');
                }
                format_toml_key(ch.key(), &mut sub);
                subtables.push((ch, sub, depth + 1));
            } else {
                format_toml_key(ch.key(), out);
                out.push_str(" = ");
                write_toml_inline_value(ch, out, depth + 1);
                out.push('\n');
            }
        }
        for item in subtables.into_iter().rev() {
            stack.push(item);
        }
    }
}

/// Serializes a [`Document`] into TOML v1.0.0 text.
#[inline]
pub fn write_doc_toml(doc: &Document<'_>, out: &mut String) {
    if let Some(root) = doc.root() {
        write_node_toml(root, out);
    }
}

/// Emits the `toml-test` typed JSON representation of a parsed TOML [`Node`] (`conformance/`).
pub fn write_typed_toml_json(node: Node<'_, '_>, out: &mut String) {
    match node.kind() {
        NodeKind::Object | NodeKind::Array => {
            let is_map = node.kind() == NodeKind::Object;
            out.push(if is_map { '{' } else { '[' });
            let mut first = true;
            for ch in node.children() {
                if !first {
                    out.push(',');
                }
                first = false;
                if is_map {
                    write_escaped_json_str(ch.key(), out);
                    out.push(':');
                }
                write_typed_toml_json(ch, out);
            }
            out.push(if is_map { '}' } else { ']' });
        }
        kind => {
            let mut val_buf = String::new();
            let (type_name, val_str): (&str, &str) = match kind {
                NodeKind::Bool => (
                    "bool",
                    if node.as_bool() == Some(true) {
                        "true"
                    } else {
                        "false"
                    },
                ),
                NodeKind::Int => {
                    use std::fmt::Write as _;
                    let _ = write!(val_buf, "{}", node.as_i64().unwrap_or(0));
                    ("integer", &val_buf)
                }
                NodeKind::Float => {
                    val_buf = node.text().chars().filter(|&c| c != '_').collect();
                    ("float", &val_buf)
                }
                NodeKind::String => ("string", node.text()),
                NodeKind::Date => ("date-local", node.text()),
                NodeKind::Time => ("time-local", node.text()),
                NodeKind::LocalDateTime => ("datetime-local", node.text()),
                NodeKind::OffsetDateTime => ("datetime", node.text()),
                _ => ("unknown", node.text()),
            };
            out.push_str("{\"type\":");
            write_escaped_json_str(type_name, out);
            out.push_str(",\"value\":");
            write_escaped_json_str(val_str, out);
            out.push('}');
        }
    }
}
