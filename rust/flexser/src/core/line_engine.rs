// SPDX-License-Identifier: MIT

//! Shared single-pass line, section, and stanza configuration engine powering `INI`, `.env`,
//! Java `.properties`, `gitconfig`, and Debian `deb822` over the 16-byte [`Document`] tape.

use fearless_simd::Level;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::escape::decode_utf16_escape;
use crate::core::simd_scan::{find_byte, strip_utf8_bom, validate_utf8_at};
use crate::core::tape::{Document, Format, Node, NodeKind, RawSpan, TapeNode, pack_first8};

/// Maximum dotted `[a.b.c...]` section nesting depth in INI documents, synchronized with C++.
pub const MAX_INI_SECTION_DEPTH: usize = 256;

const INDEX_THRESHOLD: usize = 8;

#[inline]
fn trim_horiz_ws(mut s: &[u8], mut off: usize) -> (&[u8], usize) {
    while let Some(&b) = s.first() {
        if matches!(b, b' ' | b'\t') {
            s = &s[1..];
            off += 1;
        } else {
            break;
        }
    }
    while let Some(&b) = s.last() {
        if matches!(b, b' ' | b'\t' | b'\r') {
            s = &s[..s.len() - 1];
        } else {
            break;
        }
    }
    (s, off)
}

#[inline]
fn classify_bare_scalar(bytes: &[u8]) -> (NodeKind, bool) {
    if bytes == b"true" {
        return (NodeKind::Bool, true);
    }
    if bytes == b"false" {
        return (NodeKind::Bool, false);
    }
    if !bytes.is_empty() && bytes[0] != b'+' {
        let digits = if bytes[0] == b'-' { &bytes[1..] } else { bytes };
        if !digits.is_empty()
            && !(digits.len() > 1 && digits[0] == b'0')
            && digits.iter().all(u8::is_ascii_digit)
            && let Ok(s) = std::str::from_utf8(bytes)
            && s.parse::<i64>().is_ok()
        {
            return (NodeKind::Int, false);
        }
        if (bytes.contains(&b'.') || bytes.contains(&b'e') || bytes.contains(&b'E'))
            && let Ok(s) = std::str::from_utf8(bytes)
            && s.parse::<f64>().is_ok_and(f64::is_finite)
        {
            return (NodeKind::Float, false);
        }
    }
    (NodeKind::String, false)
}

#[inline]
fn hash_staging_key(key: &[u8]) -> u64 {
    let first8 = pack_first8(key);
    let mut h = first8 ^ ((key.len() as u64).wrapping_mul(0x9E37_79B9_7F4A_7C15));
    if key.len() > 8 {
        let tail = u64::from_le_bytes(key[key.len() - 8..].try_into().unwrap_or([0; 8]));
        h ^= tail.rotate_left(29);
        if key.len() > 16 {
            for chunk in key[8..key.len() - 8].chunks(8) {
                h = (h ^ pack_first8(chunk)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
            }
        }
    }
    h = (h ^ (h >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
    h = (h ^ (h >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
    h ^ (h >> 31)
}

#[derive(Clone, Copy, Default)]
struct ChildSlot {
    hash: u64,
    child_plus_one: usize,
}

struct StagingNode {
    kind: NodeKind,
    key: RawSpan,
    val: RawSpan,
    bool_val: bool,
    children: Vec<usize>,
    index: Vec<ChildSlot>,
}

struct StagingTree {
    nodes: Vec<StagingNode>,
}

impl StagingTree {
    fn new_root_object() -> Self {
        Self {
            nodes: vec![StagingNode {
                kind: NodeKind::Object,
                key: RawSpan::default(),
                val: RawSpan::default(),
                bool_val: false,
                children: Vec::new(),
                index: Vec::new(),
            }],
        }
    }

    #[inline]
    fn resolve_bytes<'a>(raw: &'a [u8], arena: &'a [u8], span: RawSpan) -> &'a [u8] {
        let s = span.off as usize;
        let e = s + (span.len as usize);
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
        h: u64,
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
        let mut slot = (h as usize) & mask;
        loop {
            let ent = pnode.index[slot];
            if ent.child_plus_one == 0 {
                return None;
            }
            let cid = ent.child_plus_one - 1;
            if ent.hash == h && Self::resolve_bytes(raw, arena, self.nodes[cid].key) == target {
                return Some(cid);
            }
            slot = (slot + 1) & mask;
        }
    }

    fn insert_child_indexed(
        &mut self,
        parent: usize,
        cid: usize,
        h: u64,
        raw: &[u8],
        arena: &[u8],
    ) {
        self.nodes[parent].children.push(cid);
        let count = self.nodes[parent].children.len();
        if count < INDEX_THRESHOLD {
            return;
        }
        let cur_cap = self.nodes[parent].index.len();
        if cur_cap == 0 || count * 2 > cur_cap {
            let new_cap = (cur_cap * 2).max(16);
            let mut new_idx = vec![ChildSlot::default(); new_cap];
            let mask = new_cap - 1;
            let children_snapshot = self.nodes[parent].children.clone();
            for existing_cid in children_snapshot {
                let kbytes = Self::resolve_bytes(raw, arena, self.nodes[existing_cid].key);
                let eh = hash_staging_key(kbytes);
                let mut s = (eh as usize) & mask;
                while new_idx[s].child_plus_one != 0 {
                    s = (s + 1) & mask;
                }
                new_idx[s] = ChildSlot {
                    hash: eh,
                    child_plus_one: existing_cid + 1,
                };
            }
            self.nodes[parent].index = new_idx;
        } else {
            let mask = cur_cap - 1;
            let mut s = (h as usize) & mask;
            while self.nodes[parent].index[s].child_plus_one != 0 {
                s = (s + 1) & mask;
            }
            self.nodes[parent].index[s] = ChildSlot {
                hash: h,
                child_plus_one: cid + 1,
            };
        }
    }

    fn ensure_object_child(
        &mut self,
        parent: usize,
        key: RawSpan,
        raw: &[u8],
        arena: &[u8],
    ) -> Result<usize> {
        let target = Self::resolve_bytes(raw, arena, key);
        let h = hash_staging_key(target);
        if let Some(cid) = self.lookup_child(parent, target, h, raw, arena) {
            if self.nodes[cid].kind != NodeKind::Object {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    key.off as usize,
                    "section collides with existing scalar key",
                ));
            }
            return Ok(cid);
        }
        let nid = self.nodes.len();
        self.nodes.push(StagingNode {
            kind: NodeKind::Object,
            key,
            val: RawSpan::default(),
            bool_val: false,
            children: Vec::new(),
            index: Vec::new(),
        });
        self.insert_child_indexed(parent, nid, h, raw, arena);
        Ok(nid)
    }

    fn upsert_leaf(
        &mut self,
        parent: usize,
        kind: NodeKind,
        key: RawSpan,
        val: RawSpan,
        bool_val: bool,
        backing: (&[u8], &[u8]),
    ) -> Result<()> {
        let (raw, arena) = backing;
        let target = Self::resolve_bytes(raw, arena, key);
        let h = hash_staging_key(target);
        if let Some(cid) = self.lookup_child(parent, target, h, raw, arena) {
            if self.nodes[cid].kind == NodeKind::Object {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    key.off as usize,
                    "scalar key collides with existing section object",
                ));
            }
            self.nodes[cid].kind = kind;
            self.nodes[cid].val = val;
            self.nodes[cid].bool_val = bool_val;
            return Ok(());
        }
        let nid = self.nodes.len();
        self.nodes.push(StagingNode {
            kind,
            key,
            val,
            bool_val,
            children: Vec::new(),
            index: Vec::new(),
        });
        self.insert_child_indexed(parent, nid, h, raw, arena);
        Ok(())
    }

    fn emit_into(self, doc: &mut Document<'_>) {
        enum Action {
            Enter {
                staging_idx: usize,
                parent_tape: u32,
            },
            Close {
                tape_idx: u32,
            },
        }
        let mut work = Vec::with_capacity(32);
        work.push(Action::Enter {
            staging_idx: 0,
            parent_tape: TapeNode::NULL_IDX,
        });
        while let Some(act) = work.pop() {
            match act {
                Action::Close { tape_idx } => doc.close_container(tape_idx),
                Action::Enter {
                    staging_idx,
                    parent_tape,
                } => {
                    let sn = &self.nodes[staging_idx];
                    if sn.kind == NodeKind::Object {
                        let tidx = doc.push_container(
                            NodeKind::Object,
                            parent_tape,
                            sn.key,
                            false,
                            0,
                            false,
                        );
                        work.push(Action::Close { tape_idx: tidx });
                        for &ch in sn.children.iter().rev() {
                            work.push(Action::Enter {
                                staging_idx: ch,
                                parent_tape: tidx,
                            });
                        }
                    } else {
                        doc.push_leaf(sn.kind, parent_tape, sn.key, sn.val, sn.bool_val);
                    }
                }
            }
        }
    }
}

fn unescape_ini_quoted(
    slice: &[u8],
    base_off: usize,
    mut arena: Option<&mut Vec<u8>>,
) -> Result<RawSpan> {
    if !slice.contains(&b'\\') {
        return Ok(RawSpan {
            off: base_off as u32,
            len: slice.len() as u32,
            in_arena: false,
        });
    }
    let a_off = arena.as_deref().map_or(0u32, |a| a.len() as u32);
    let mut i = 0usize;
    let mut utf8_buf = [0u8; 4];
    while i < slice.len() {
        if slice[i] != b'\\' {
            if let Some(buf) = arena.as_deref_mut() {
                buf.push(slice[i]);
            }
            i += 1;
            continue;
        }
        let esc_pos = base_off + i;
        i += 1;
        if i >= slice.len() {
            return Err(Error::new(
                ErrorCode::InvalidEscape,
                esc_pos,
                "dangling '\\' in quoted string",
            ));
        }
        let e = slice[i];
        i += 1;
        match e {
            b'n' => {
                if let Some(buf) = arena.as_deref_mut() {
                    buf.push(b'\n');
                }
            }
            b'r' => {
                if let Some(buf) = arena.as_deref_mut() {
                    buf.push(b'\r');
                }
            }
            b't' => {
                if let Some(buf) = arena.as_deref_mut() {
                    buf.push(b'\t');
                }
            }
            b'0' => {
                if let Some(buf) = arena.as_deref_mut() {
                    buf.push(0);
                }
            }
            b'\\' | b'"' | b'\'' | b';' | b'#' | b':' | b'=' => {
                if let Some(buf) = arena.as_deref_mut() {
                    buf.push(e);
                }
            }
            b'u' => {
                let (encoded, consumed) =
                    decode_utf16_escape(&slice[i..], base_off + i, esc_pos, &mut utf8_buf)?;
                i += consumed;
                if let Some(buf) = arena.as_deref_mut() {
                    buf.extend_from_slice(encoded);
                }
            }
            _ => {
                return Err(Error::new(
                    ErrorCode::InvalidEscape,
                    esc_pos,
                    "invalid escape sequence in quoted configuration value",
                ));
            }
        }
    }
    let a_len = arena.map_or(0u32, |a| (a.len() as u32) - a_off);
    Ok(RawSpan {
        off: a_off,
        len: a_len,
        in_arena: true,
    })
}

fn run_ini<'a>(raw: &'a [u8], mut doc: Option<&mut Document<'a>>) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);
    if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Ini, (raw.len() / 16) + 16);
    }

    let mut scratch_arena = Vec::new();
    let mut tree = StagingTree::new_root_object();
    let mut cur_sec = 0usize;
    let level = Level::new();
    let mut pos = bom;

    while pos < raw.len() {
        let rel_nl = find_byte(level, &raw[pos..], b'\n').unwrap_or(raw.len() - pos);
        let line_raw = &raw[pos..pos + rel_nl];
        let line_off = pos;
        let _ = validate_utf8_at(line_raw, line_off)?;
        pos += if pos + rel_nl < raw.len() {
            rel_nl + 1
        } else {
            rel_nl
        };

        let (line, loff) = trim_horiz_ws(line_raw, line_off);
        if line.is_empty() || line[0] == b';' || line[0] == b'#' {
            continue;
        }

        if line[0] == b'[' {
            let Some(close_rel) = line.iter().position(|&b| b == b']') else {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    loff,
                    "unclosed '[' in INI section header",
                ));
            };
            let (tail, tail_off) = trim_horiz_ws(&line[close_rel + 1..], loff + close_rel + 1);
            if !tail.is_empty() && tail[0] != b';' && tail[0] != b'#' {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    tail_off,
                    "unexpected trailing tokens after INI section header",
                ));
            }
            let (sec_body, sec_off) = trim_horiz_ws(&line[1..close_rel], loff + 1);
            if sec_body.is_empty() {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    loff,
                    "empty INI section header",
                ));
            }
            let mut parent = 0usize;
            let mut seg_start = 0usize;
            let mut depth = 0usize;
            for i in 0..=sec_body.len() {
                if i == sec_body.len() || sec_body[i] == b'.' {
                    depth += 1;
                    if depth > MAX_INI_SECTION_DEPTH {
                        return Err(Error::new(
                            ErrorCode::DepthLimitExceeded,
                            sec_off + seg_start,
                            "INI dotted section nesting exceeds MAX_INI_SECTION_DEPTH",
                        ));
                    }
                    let (seg, seg_off) =
                        trim_horiz_ws(&sec_body[seg_start..i], sec_off + seg_start);
                    if seg.is_empty() {
                        return Err(Error::new(
                            ErrorCode::InvalidSyntax,
                            sec_off + seg_start,
                            "empty dotted segment in INI section header",
                        ));
                    }
                    let kspan = RawSpan {
                        off: seg_off as u32,
                        len: seg.len() as u32,
                        in_arena: false,
                    };
                    let arena_ref: &[u8] = match doc.as_deref() {
                        Some(d) => d.arena_slice(),
                        None => &scratch_arena,
                    };
                    parent = tree.ensure_object_child(parent, kspan, raw, arena_ref)?;
                    seg_start = i + 1;
                }
            }
            cur_sec = parent;
            continue;
        }

        let (kspan, after_key_rel) = if line[0] == b'"' {
            let mut p = 1usize;
            while p < line.len() && line[p] != b'"' {
                p += if line[p] == b'\\' && p + 1 < line.len() {
                    2
                } else {
                    1
                };
            }
            if p >= line.len() {
                return Err(Error::new(
                    ErrorCode::UnclosedQuote,
                    loff,
                    "unclosed quoted INI key",
                ));
            }
            let arena_out: &mut Vec<u8> = match doc.as_deref_mut() {
                Some(d) => d.arena_mut(),
                None => &mut scratch_arena,
            };
            let ks = unescape_ini_quoted(&line[1..p], loff + 1, Some(arena_out))?;
            (ks, p + 1)
        } else {
            let Some(sep_rel) = line.iter().position(|&b| b == b'=' || b == b':') else {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    loff,
                    "expected '=' or ':' in INI entry",
                ));
            };
            let (kb, koff) = trim_horiz_ws(&line[..sep_rel], loff);
            if kb.is_empty() {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    loff,
                    "empty key in INI entry",
                ));
            }
            (
                RawSpan {
                    off: koff as u32,
                    len: kb.len() as u32,
                    in_arena: false,
                },
                sep_rel,
            )
        };

        let (rest_after_key, rest_off) =
            trim_horiz_ws(&line[after_key_rel..], loff + after_key_rel);
        if rest_after_key.is_empty() || (rest_after_key[0] != b'=' && rest_after_key[0] != b':') {
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                rest_off,
                "expected '=' or ':' after INI key",
            ));
        }
        let (val_raw, voff) = trim_horiz_ws(&rest_after_key[1..], rest_off + 1);

        let (vkind, vspan, vbool) = if val_raw.first() == Some(&b'"') {
            let mut p = 1usize;
            while p < val_raw.len() && val_raw[p] != b'"' {
                p += if val_raw[p] == b'\\' && p + 1 < val_raw.len() {
                    2
                } else {
                    1
                };
            }
            if p >= val_raw.len() {
                return Err(Error::new(
                    ErrorCode::UnclosedQuote,
                    voff,
                    "unclosed double-quoted INI value",
                ));
            }
            let (tail, toff) = trim_horiz_ws(&val_raw[p + 1..], voff + p + 1);
            if !tail.is_empty() && tail[0] != b';' && tail[0] != b'#' {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    toff,
                    "unexpected trailing tokens after quoted INI value",
                ));
            }
            let arena_out: &mut Vec<u8> = match doc.as_deref_mut() {
                Some(d) => d.arena_mut(),
                None => &mut scratch_arena,
            };
            let vs = unescape_ini_quoted(&val_raw[1..p], voff + 1, Some(arena_out))?;
            (NodeKind::String, vs, false)
        } else if val_raw.first() == Some(&b'\'') {
            let Some(end_q) = val_raw[1..].iter().position(|&b| b == b'\'') else {
                return Err(Error::new(
                    ErrorCode::UnclosedQuote,
                    voff,
                    "unclosed single-quoted INI value",
                ));
            };
            let p = 1 + end_q;
            let (tail, toff) = trim_horiz_ws(&val_raw[p + 1..], voff + p + 1);
            if !tail.is_empty() && tail[0] != b';' && tail[0] != b'#' {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    toff,
                    "unexpected trailing tokens after single-quoted INI value",
                ));
            }
            (
                NodeKind::String,
                RawSpan {
                    off: (voff + 1) as u32,
                    len: end_q as u32,
                    in_arena: false,
                },
                false,
            )
        } else {
            let mut cut = val_raw.len();
            for (i, &b) in val_raw.iter().enumerate() {
                if (b == b';' || b == b'#') && (i == 0 || matches!(val_raw[i - 1], b' ' | b'\t')) {
                    cut = i;
                    break;
                }
            }
            let (bare, boff) = trim_horiz_ws(&val_raw[..cut], voff);
            let (kind, bval) = classify_bare_scalar(bare);
            (
                kind,
                RawSpan {
                    off: boff as u32,
                    len: bare.len() as u32,
                    in_arena: false,
                },
                bval,
            )
        };

        let arena_ref: &[u8] = match doc.as_deref() {
            Some(d) => d.arena_slice(),
            None => &scratch_arena,
        };
        tree.upsert_leaf(cur_sec, vkind, kspan, vspan, vbool, (raw, arena_ref))?;
    }

    if let Some(d) = doc {
        tree.emit_into(d);
    }
    Ok(())
}

/// Validates sectioned INI configuration text in a single pass without retaining a DOM.
pub fn validate_ini(raw: &[u8]) -> Result<()> {
    run_ini(raw, None)
}

/// Parses sectioned INI configuration text into `doc`.
pub fn parse_ini_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_ini(raw, Some(doc))
}

#[inline]
fn needs_ini_token_quotes(s: &str, is_key: bool) -> bool {
    let bytes = s.as_bytes();
    if bytes.is_empty() || bytes[0] <= 0x20 || bytes[bytes.len() - 1] <= 0x20 {
        return true;
    }
    for &b in bytes {
        if b < 0x20
            || b == 0x7F
            || matches!(b, b';' | b'#' | b'=' | b'"' | b'\'' | b'\\' | b'\n' | b'\r')
            || (is_key && matches!(b, b':' | b'[' | b']'))
        {
            return true;
        }
    }
    !is_key && classify_bare_scalar(bytes).0 != NodeKind::String
}

/// Serializes a [`Document`] into canonical INI text using an explicit iterative stack.
pub fn write_doc_ini(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    let mut stack: Vec<(Node<'_, '_>, String)> = vec![(root, String::new())];
    while let Some((obj, prefix)) = stack.pop() {
        if !prefix.is_empty() {
            if !out.is_empty() {
                out.push('\n');
            }
            out.push('[');
            out.push_str(&prefix);
            out.push_str("]\n");
        }
        for ch in obj.children() {
            if ch.is_container() || ch.is_null() {
                continue;
            }
            let k = ch.key();
            if needs_ini_token_quotes(k, true) {
                crate::core::brace_engine::write_escaped_json_str(k, out);
            } else {
                out.push_str(k);
            }
            out.push_str(" = ");
            if ch.kind() == NodeKind::Bool {
                out.push_str(if ch.as_bool() == Some(true) {
                    "true"
                } else {
                    "false"
                });
            } else if ch.kind() == NodeKind::String && needs_ini_token_quotes(ch.text(), false) {
                crate::core::brace_engine::write_escaped_json_str(ch.text(), out);
            } else {
                out.push_str(ch.text());
            }
            out.push('\n');
        }
        let sub_objects: Vec<(Node<'_, '_>, String)> = obj
            .children()
            .filter(|ch| ch.is_object())
            .map(|ch| {
                let sub = if prefix.is_empty() {
                    String::from(ch.key())
                } else {
                    format!("{prefix}.{}", ch.key())
                };
                (ch, sub)
            })
            .collect();
        for item in sub_objects.into_iter().rev() {
            stack.push(item);
        }
    }
}

#[inline]
const fn is_env_key_char(b: u8, first: bool) -> bool {
    b.is_ascii_alphabetic()
        || b == b'_'
        || (!first && (b.is_ascii_digit() || b == b'.' || b == b'-'))
}

#[inline]
fn check_env_segment_utf8_no_nul(bytes: &[u8], base_off: usize) -> Result<()> {
    let _ = validate_utf8_at(bytes, base_off)?;
    if let Some(rel) = bytes.iter().position(|&b| b == 0) {
        return Err(Error::new(
            ErrorCode::InvalidSyntax,
            base_off + rel,
            "NUL byte is forbidden in .env input",
        ));
    }
    Ok(())
}

fn run_env<'a>(raw: &'a [u8], mut doc: Option<&mut Document<'a>>) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);
    let root_idx = if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Env, (raw.len() / 16) + 8);
        d.push_container(
            NodeKind::Object,
            TapeNode::NULL_IDX,
            RawSpan::default(),
            false,
            0,
            false,
        )
    } else {
        0
    };

    let level = Level::new();
    let end = raw.len();
    let mut pos = bom;
    let skip_sp = |mut p: usize| -> usize {
        while p < end && matches!(raw[p], b' ' | b'\t' | b'\r') {
            p += 1;
        }
        p
    };

    while pos < end {
        pos = skip_sp(pos);
        if pos >= end {
            break;
        }
        if raw[pos] == b'\n' {
            pos += 1;
            continue;
        }
        if raw[pos] == b'#' {
            let rel = find_byte(level, &raw[pos..], b'\n').unwrap_or(end - pos);
            check_env_segment_utf8_no_nul(&raw[pos..pos + rel], pos)?;
            pos = (pos + rel + 1).min(end);
            continue;
        }
        if raw[pos..].starts_with(b"export")
            && pos + 6 < end
            && matches!(raw[pos + 6], b' ' | b'\t')
        {
            let saved = pos;
            let after_exp = skip_sp(pos + 6);
            pos = if after_exp < end && raw[after_exp] != b'=' {
                after_exp
            } else {
                saved
            };
        }

        let kspan = if raw[pos] == b'"' {
            let ks = pos + 1;
            let mut p = ks;
            while p < end && raw[p] != b'"' && raw[p] != b'\n' {
                p += if raw[p] == b'\\' && p + 1 < end { 2 } else { 1 };
            }
            check_env_segment_utf8_no_nul(&raw[ks..p.min(end)], ks)?;
            if p >= end || raw[p] != b'"' {
                return Err(Error::new(
                    ErrorCode::UnclosedQuote,
                    pos,
                    "unclosed quoted .env key",
                ));
            }
            let span =
                unescape_ini_quoted(&raw[ks..p], ks, doc.as_deref_mut().map(Document::arena_mut))?;
            pos = p + 1;
            span
        } else {
            if !is_env_key_char(raw[pos], true) {
                let _ = check_env_segment_utf8_no_nul(&raw[pos..(pos + 4).min(end)], pos);
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    pos,
                    "invalid .env variable name",
                ));
            }
            let ks = pos;
            pos += 1;
            while pos < end && is_env_key_char(raw[pos], false) {
                pos += 1;
            }
            RawSpan {
                off: ks as u32,
                len: (pos - ks) as u32,
                in_arena: false,
            }
        };

        pos = skip_sp(pos);
        if pos >= end || raw[pos] != b'=' {
            if pos < end {
                let _ = check_env_segment_utf8_no_nul(&raw[pos..(pos + 4).min(end)], pos);
            }
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                pos,
                "expected '=' in .env binding",
            ));
        }
        pos = skip_sp(pos + 1);

        let first = pos;
        let mut quote: u8 = 0;
        let mut quote_transitions = 0usize;
        let mut has_escape = false;
        let mut scratch = Vec::new();
        let mut using_scratch = false;

        while pos < end {
            let b = raw[pos];
            if b == 0 {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    pos,
                    "NUL byte is forbidden in .env value",
                ));
            }
            if quote == 0
                && (matches!(b, b'\n' | b' ' | b'\t' | b'\r') || (b == b'#' && pos == first))
            {
                break;
            }
            pos += 1;
            if quote != 0 && b == quote {
                quote = 0;
                quote_transitions += 1;
            } else if quote == 0 && (b == b'\'' || b == b'"') {
                quote = b;
                quote_transitions += 1;
                if quote_transitions > 1 && !using_scratch {
                    if raw[first] == b'\'' || raw[first] == b'"' {
                        scratch.extend_from_slice(&raw[first + 1..pos - 2]);
                    } else {
                        scratch.extend_from_slice(&raw[first..pos - 1]);
                    }
                    using_scratch = true;
                } else if pos - 1 > first && !using_scratch {
                    scratch.extend_from_slice(&raw[first..pos - 1]);
                    using_scratch = true;
                }
            } else if b == b'\\' && quote != b'\'' {
                has_escape = true;
                if !using_scratch {
                    let prefix_start =
                        if quote_transitions == 1 && (raw[first] == b'"' || raw[first] == b'\'') {
                            first + 1
                        } else {
                            first
                        };
                    scratch.extend_from_slice(&raw[prefix_start..pos - 1]);
                    using_scratch = true;
                }
                if pos >= end {
                    return Err(Error::new(
                        ErrorCode::InvalidEscape,
                        pos - 1,
                        "dangling '\\' in .env value",
                    ));
                }
                let ec = raw[pos];
                pos += 1;
                let out_b = match ec {
                    b'n' => b'\n',
                    b'r' => b'\r',
                    b't' => b'\t',
                    b'\\' | b'\'' | b'"' | b'$' | b' ' => ec,
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidEscape,
                            pos - 2,
                            "invalid escape sequence in .env value",
                        ));
                    }
                };
                scratch.push(out_b);
            } else if quote == 0 && quote_transitions == 2 && !using_scratch {
                scratch.extend_from_slice(&raw[first + 1..pos - 2]);
                scratch.push(b);
                using_scratch = true;
            } else if using_scratch {
                scratch.push(b);
            }
        }
        let token_end = pos;
        let _ = validate_utf8_at(&raw[first..token_end], first)?;
        if quote != 0 {
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                first,
                "unclosed quote in .env value",
            ));
        }

        pos = skip_sp(pos);
        if pos < end && raw[pos] == b'#' {
            let rel = find_byte(level, &raw[pos..], b'\n').unwrap_or(end - pos);
            check_env_segment_utf8_no_nul(&raw[pos..pos + rel], pos)?;
            pos = (pos + rel).min(end);
        }
        if pos < end && raw[pos] != b'\n' {
            let _ = check_env_segment_utf8_no_nul(&raw[pos..(pos + 4).min(end)], pos);
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                pos,
                "unexpected trailing tokens on .env line",
            ));
        }
        if pos < end && raw[pos] == b'\n' {
            pos += 1;
        }

        if let Some(d) = doc.as_deref_mut() {
            let vspan = if using_scratch || has_escape {
                d.append_arena(&scratch)
            } else if quote_transitions == 2 {
                RawSpan {
                    off: (first + 1) as u32,
                    len: (token_end - first - 2) as u32,
                    in_arena: false,
                }
            } else {
                RawSpan {
                    off: first as u32,
                    len: (token_end - first) as u32,
                    in_arena: false,
                }
            };
            d.push_leaf(NodeKind::String, root_idx, kspan, vspan, false);
        }
    }

    if let Some(d) = doc {
        d.close_container(root_idx);
    }
    Ok(())
}

/// Validates `.env` bindings in a single pass without constructing a DOM tape.
pub fn validate_env(raw: &[u8]) -> Result<()> {
    run_env(raw, None)
}

/// Parses `.env` bindings into `doc` as a flat root [`NodeKind::Object`].
pub fn parse_env_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_env(raw, Some(doc))
}

#[inline]
fn can_emit_bare_env_key(k: &str) -> bool {
    let b = k.as_bytes();
    !b.is_empty()
        && b != b"export"
        && is_env_key_char(b[0], true)
        && b[1..].iter().all(|&ch| is_env_key_char(ch, false))
}

/// Serializes a [`Document`] into `.env` `KEY=VALUE` lines.
pub fn write_doc_env(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    for ch in root.children() {
        if ch.is_container() || ch.is_null() {
            continue;
        }
        let k = ch.key();
        if can_emit_bare_env_key(k) {
            out.push_str(k);
        } else {
            crate::core::brace_engine::write_escaped_json_str(k, out);
        }
        out.push('=');
        let v = ch.text();
        if v.is_empty() || v.contains([' ', '\t', '#', '"', '\'', '\\', '\n', '\r', '$']) {
            out.push('"');
            for c in v.chars() {
                match c {
                    '\n' => out.push_str("\\n"),
                    '\r' => out.push_str("\\r"),
                    '\t' => out.push_str("\\t"),
                    '"' | '\\' | '$' => {
                        out.push('\\');
                        out.push(c);
                    }
                    _ => out.push(c),
                }
            }
            out.push('"');
        } else {
            out.push_str(v);
        }
        out.push('\n');
    }
}

fn unescape_properties_bytes(
    src: &[u8],
    base_off: usize,
    mut out: Option<&mut Vec<u8>>,
) -> Result<RawSpan> {
    let a_off = out.as_deref().map_or(0u32, |a| a.len() as u32);
    let mut i = 0usize;
    let mut utf8_buf = [0u8; 4];
    while i < src.len() {
        let b = src[i];
        let esc_pos = base_off + i;
        i += 1;
        if b != b'\\' {
            if let Some(buf) = out.as_deref_mut() {
                buf.push(b);
            }
            continue;
        }
        if i >= src.len() {
            if let Some(buf) = out.as_deref_mut() {
                buf.push(b'\\');
            }
            break;
        }
        let e = src[i];
        i += 1;
        match e {
            b't' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b'\t');
                }
            }
            b'n' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b'\n');
                }
            }
            b'r' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b'\r');
                }
            }
            b'f' => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(b'\x0C');
                }
            }
            b'u' => {
                let (encoded, consumed) =
                    decode_utf16_escape(&src[i..], base_off + i, esc_pos, &mut utf8_buf)?;
                i += consumed;
                if let Some(buf) = out.as_deref_mut() {
                    buf.extend_from_slice(encoded);
                }
            }
            _ => {
                if let Some(buf) = out.as_deref_mut() {
                    buf.push(e);
                }
            }
        }
    }
    let a_len = out.map_or(0u32, |a| (a.len() as u32) - a_off);
    Ok(RawSpan {
        off: a_off,
        len: a_len,
        in_arena: true,
    })
}

#[inline]
fn ltrim_prop(mut s: &[u8], mut off: usize) -> (&[u8], usize) {
    while let Some(&b) = s.first() {
        if matches!(b, b' ' | b'\t' | b'\x0C') {
            s = &s[1..];
            off += 1;
        } else {
            break;
        }
    }
    (s, off)
}

#[inline]
fn has_odd_trailing_backslash(line: &[u8]) -> bool {
    let mut bs = 0usize;
    while bs < line.len() && line[line.len() - 1 - bs] == b'\\' {
        bs += 1;
    }
    (bs & 1) != 0
}

fn run_properties<'a>(raw: &'a [u8], mut doc: Option<&mut Document<'a>>) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);
    let root_idx = if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Properties, (raw.len() / 16) + 8);
        d.push_container(
            NodeKind::Object,
            TapeNode::NULL_IDX,
            RawSpan::default(),
            false,
            0,
            false,
        )
    } else {
        0
    };

    let level = Level::new();
    let end = raw.len();
    let mut pos = bom;
    let mut logical = Vec::new();

    let next_line = |p: &mut usize| -> Result<Option<(&'a [u8], usize)>> {
        if *p >= end {
            return Ok(None);
        }
        let loff = *p;
        let rel = find_byte(level, &raw[*p..], b'\n').unwrap_or(end - *p);
        let mut ln = &raw[*p..*p + rel];
        let _ = validate_utf8_at(ln, loff)?;
        *p += if *p + rel < end { rel + 1 } else { rel };
        if ln.last() == Some(&b'\r') {
            ln = &ln[..ln.len() - 1];
        }
        Ok(Some((ln, loff)))
    };

    while let Some((raw_ln, ln_off)) = next_line(&mut pos)? {
        let (trimmed, entry_off) = ltrim_prop(raw_ln, ln_off);
        if trimmed.is_empty() || trimmed[0] == b'#' || trimmed[0] == b'!' {
            continue;
        }
        let mut cont = has_odd_trailing_backslash(trimmed);
        let (active, borrowed): (&[u8], bool) = if cont {
            logical.clear();
            logical.extend_from_slice(&trimmed[..trimmed.len() - 1]);
            while cont {
                let Some((cln, _)) = next_line(&mut pos)? else {
                    break;
                };
                let (ct, _) = ltrim_prop(cln, 0);
                cont = has_odd_trailing_backslash(ct);
                let take = if cont { ct.len() - 1 } else { ct.len() };
                logical.extend_from_slice(&ct[..take]);
            }
            (&logical, false)
        } else {
            (trimmed, true)
        };

        let mut i = 0usize;
        let mut kbs = false;
        while i < active.len() {
            let b = active[i];
            if b == b'\\' {
                kbs = true;
                i += if i + 1 < active.len() { 2 } else { 1 };
                continue;
            }
            if matches!(b, b'=' | b':' | b' ' | b'\t' | b'\x0C') {
                break;
            }
            i += 1;
        }
        let key_end = i;
        while i < active.len() && matches!(active[i], b' ' | b'\t' | b'\x0C') {
            i += 1;
        }
        if i < active.len() && (active[i] == b'=' || active[i] == b':') {
            i += 1;
            while i < active.len() && matches!(active[i], b' ' | b'\t' | b'\x0C') {
                i += 1;
            }
        }
        let val_start = i;
        let vbs = active[val_start..].contains(&b'\\');

        let kspan = if borrowed && !kbs {
            RawSpan {
                off: entry_off as u32,
                len: key_end as u32,
                in_arena: false,
            }
        } else {
            unescape_properties_bytes(
                &active[..key_end],
                entry_off,
                doc.as_deref_mut().map(Document::arena_mut),
            )?
        };

        let vspan = if borrowed && !vbs {
            RawSpan {
                off: (entry_off + val_start) as u32,
                len: (active.len() - val_start) as u32,
                in_arena: false,
            }
        } else {
            unescape_properties_bytes(
                &active[val_start..],
                entry_off + val_start,
                doc.as_deref_mut().map(Document::arena_mut),
            )?
        };

        if let Some(d) = doc.as_deref_mut() {
            d.push_leaf(NodeKind::String, root_idx, kspan, vspan, false);
        }
    }

    if let Some(d) = doc {
        d.close_container(root_idx);
    }
    Ok(())
}

/// Validates Java `.properties` input in a single pass without retaining a DOM.
pub fn validate_properties(raw: &[u8]) -> Result<()> {
    run_properties(raw, None)
}

/// Parses Java `.properties` entries into `doc`.
pub fn parse_properties_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_properties(raw, Some(doc))
}

fn push_properties_escaped(s: &str, is_key: bool, out: &mut String) {
    let mut leading_ws = true;
    for (idx, c) in s.chars().enumerate() {
        match c {
            '\\' => {
                leading_ws = false;
                out.push_str("\\\\");
            }
            '\n' => {
                leading_ws = false;
                out.push_str("\\n");
            }
            '\r' => {
                leading_ws = false;
                out.push_str("\\r");
            }
            '\t' => {
                out.push_str("\\t");
            }
            '\x0C' => {
                out.push_str("\\f");
            }
            ' ' => {
                if is_key || leading_ws {
                    out.push_str("\\ ");
                } else {
                    out.push(' ');
                }
            }
            '=' | ':' if is_key => {
                leading_ws = false;
                out.push('\\');
                out.push(c);
            }
            '#' | '!' if is_key && idx == 0 => {
                leading_ws = false;
                out.push('\\');
                out.push(c);
            }
            _ => {
                leading_ws = false;
                out.push(c);
            }
        }
    }
}

/// Serializes a [`Document`] into `.properties` `key=value` text.
pub fn write_doc_properties(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    for ch in root.children() {
        if ch.is_container() || ch.is_null() {
            continue;
        }
        push_properties_escaped(ch.key(), true, out);
        out.push('=');
        push_properties_escaped(ch.text(), false, out);
        out.push('\n');
    }
}

#[inline]
const fn is_gitconfig_ident(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'-'
}

fn run_gitconfig<'a>(raw: &'a [u8], mut doc: Option<&mut Document<'a>>) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);
    if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::GitConfig, (raw.len() / 16) + 16);
    }

    let mut scratch_arena = Vec::new();
    let mut tree = StagingTree::new_root_object();
    let mut cur_sec = 0usize;
    let level = Level::new();
    let end = raw.len();
    let mut pos = bom;

    let skip_horiz = |mut p: usize| -> usize {
        while p < end && matches!(raw[p], b' ' | b'\t') {
            p += 1;
        }
        p
    };

    while pos < end {
        while pos < end && matches!(raw[pos], b' ' | b'\t' | b'\r' | b'\n') {
            pos += 1;
        }
        if pos >= end {
            break;
        }
        if raw[pos] == b'#' || raw[pos] == b';' {
            let rel = find_byte(level, &raw[pos..], b'\n').unwrap_or(end - pos);
            let _ = validate_utf8_at(&raw[pos..pos + rel], pos)?;
            pos = (pos + rel + 1).min(end);
            continue;
        }

        if raw[pos] == b'[' {
            let sec_off = pos;
            pos = skip_horiz(pos + 1);
            let s0 = pos;
            while pos < end && (is_gitconfig_ident(raw[pos]) || raw[pos] == b'.') {
                pos += 1;
            }
            if pos == s0 {
                let _ = validate_utf8_at(&raw[sec_off..(pos + 4).min(end)], sec_off)?;
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    sec_off,
                    "empty gitconfig section name",
                ));
            }
            let sec_raw = &raw[s0..pos];
            pos = skip_horiz(pos);
            let has_upper = sec_raw.iter().any(u8::is_ascii_uppercase);
            let sec_span = if pos < end && raw[pos] == b'"' {
                let mut sbuf = sec_raw.to_ascii_lowercase();
                sbuf.push(b'.');
                pos += 1;
                let sub_start = pos;
                while pos < end && raw[pos] != b'"' {
                    if raw[pos] == b'\n' {
                        let _ = validate_utf8_at(&raw[sub_start..pos], sub_start)?;
                        return Err(Error::new(
                            ErrorCode::UnclosedQuote,
                            pos,
                            "newline inside gitconfig subsection quote",
                        ));
                    }
                    if raw[pos] == b'\\' && pos + 1 < end {
                        pos += 1;
                    }
                    sbuf.push(raw[pos]);
                    pos += 1;
                }
                let _ = validate_utf8_at(&raw[sub_start..pos.min(end)], sub_start)?;
                if pos >= end || raw[pos] != b'"' {
                    return Err(Error::new(
                        ErrorCode::UnclosedQuote,
                        sec_off,
                        "unclosed gitconfig subsection quote",
                    ));
                }
                pos += 1;
                let arena_out: &mut Vec<u8> = match doc.as_deref_mut() {
                    Some(d) => d.arena_mut(),
                    None => &mut scratch_arena,
                };
                let off = arena_out.len() as u32;
                arena_out.extend_from_slice(&sbuf);
                RawSpan {
                    off,
                    len: sbuf.len() as u32,
                    in_arena: true,
                }
            } else if has_upper {
                let lower = sec_raw.to_ascii_lowercase();
                let arena_out: &mut Vec<u8> = match doc.as_deref_mut() {
                    Some(d) => d.arena_mut(),
                    None => &mut scratch_arena,
                };
                let off = arena_out.len() as u32;
                arena_out.extend_from_slice(&lower);
                RawSpan {
                    off,
                    len: lower.len() as u32,
                    in_arena: true,
                }
            } else {
                RawSpan {
                    off: s0 as u32,
                    len: sec_raw.len() as u32,
                    in_arena: false,
                }
            };
            pos = skip_horiz(pos);
            if pos >= end || raw[pos] != b']' {
                if pos < end {
                    let _ = validate_utf8_at(&raw[pos..(pos + 4).min(end)], pos)?;
                }
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    pos,
                    "expected ']' closing gitconfig section header",
                ));
            }
            pos += 1;
            let arena_ref: &[u8] = match doc.as_deref() {
                Some(d) => d.arena_slice(),
                None => &scratch_arena,
            };
            cur_sec = tree.ensure_object_child(0, sec_span, raw, arena_ref)?;
            continue;
        }

        if cur_sec == 0 {
            let _ = validate_utf8_at(&raw[pos..(pos + 4).min(end)], pos)?;
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                pos,
                "gitconfig key-value binding outside section",
            ));
        }

        let k0 = pos;
        if !raw[k0].is_ascii_alphabetic() {
            let _ = validate_utf8_at(&raw[k0..(k0 + 4).min(end)], k0)?;
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                k0,
                "gitconfig key must start with an ASCII letter",
            ));
        }
        while pos < end && is_gitconfig_ident(raw[pos]) {
            pos += 1;
        }
        let rk = &raw[k0..pos];
        let kspan = if rk.iter().any(u8::is_ascii_uppercase) {
            let lower = rk.to_ascii_lowercase();
            let arena_out: &mut Vec<u8> = match doc.as_deref_mut() {
                Some(d) => d.arena_mut(),
                None => &mut scratch_arena,
            };
            let off = arena_out.len() as u32;
            arena_out.extend_from_slice(&lower);
            RawSpan {
                off,
                len: lower.len() as u32,
                in_arena: true,
            }
        } else {
            RawSpan {
                off: k0 as u32,
                len: rk.len() as u32,
                in_arena: false,
            }
        };

        pos = skip_horiz(pos);
        if pos >= end || matches!(raw[pos], b'\n' | b'\r' | b'#' | b';') {
            if pos < end && matches!(raw[pos], b'#' | b';') {
                let rel = find_byte(level, &raw[pos..], b'\n').unwrap_or(end - pos);
                let _ = validate_utf8_at(&raw[pos..pos + rel], pos)?;
                pos = (pos + rel).min(end);
            }
            let arena_ref: &[u8] = match doc.as_deref() {
                Some(d) => d.arena_slice(),
                None => &scratch_arena,
            };
            tree.upsert_leaf(
                cur_sec,
                NodeKind::Bool,
                kspan,
                RawSpan::default(),
                true,
                (raw, arena_ref),
            )?;
            continue;
        }
        if raw[pos] != b'=' {
            let _ = validate_utf8_at(&raw[pos..(pos + 4).min(end)], pos)?;
            return Err(Error::new(
                ErrorCode::InvalidSyntax,
                pos,
                "expected '=' after gitconfig key",
            ));
        }
        pos = skip_horiz(pos + 1);

        let v_start = pos;
        let mut in_quote = false;
        let mut modified = false;
        let mut vbuf = Vec::new();
        let mut last_non_ws_len = 0usize;

        while pos < end {
            let b = raw[pos];
            if !in_quote && (b == b'\n' || b == b'\r') {
                break;
            }
            if !in_quote && (b == b'#' || b == b';') {
                let _ = validate_utf8_at(&raw[v_start..pos], v_start)?;
                let rel = find_byte(level, &raw[pos..], b'\n').unwrap_or(end - pos);
                let _ = validate_utf8_at(&raw[pos..pos + rel], pos)?;
                pos = (pos + rel).min(end);
                break;
            }
            pos += 1;
            if b == b'"' {
                if !modified {
                    vbuf.extend_from_slice(&raw[v_start..pos - 1]);
                    modified = true;
                }
                in_quote = !in_quote;
                last_non_ws_len = vbuf.len();
            } else if b == b'\\' {
                if !modified {
                    vbuf.extend_from_slice(&raw[v_start..pos - 1]);
                    modified = true;
                }
                if pos < end && raw[pos] == b'\r' {
                    pos += 1;
                }
                if pos < end && raw[pos] == b'\n' {
                    pos += 1;
                    continue;
                }
                if pos >= end {
                    let _ = validate_utf8_at(&raw[v_start..pos - 1], v_start)?;
                    return Err(Error::new(
                        ErrorCode::InvalidEscape,
                        pos - 1,
                        "dangling '\\' in gitconfig value",
                    ));
                }
                let ec = raw[pos];
                pos += 1;
                let mapped = match ec {
                    b'n' => b'\n',
                    b't' => b'\t',
                    b'b' => b'\x08',
                    b'\\' | b'"' => ec,
                    _ => {
                        return Err(Error::new(
                            ErrorCode::InvalidEscape,
                            pos - 2,
                            "invalid escape sequence in gitconfig value",
                        ));
                    }
                };
                vbuf.push(mapped);
                last_non_ws_len = vbuf.len();
            } else if modified {
                vbuf.push(b);
                if in_quote || !matches!(b, b' ' | b'\t') {
                    last_non_ws_len = vbuf.len();
                }
            }
        }
        if in_quote {
            let _ = validate_utf8_at(&raw[v_start..pos], v_start)?;
            return Err(Error::new(
                ErrorCode::UnclosedQuote,
                v_start,
                "unclosed quote in gitconfig value",
            ));
        }

        let (vkind, vspan, vbool) = if modified {
            vbuf.truncate(last_non_ws_len);
            let _ = validate_utf8_at(&vbuf, v_start)?;
            let (kind, bval) = classify_bare_scalar(&vbuf);
            let arena_out: &mut Vec<u8> = match doc.as_deref_mut() {
                Some(d) => d.arena_mut(),
                None => &mut scratch_arena,
            };
            let off = arena_out.len() as u32;
            arena_out.extend_from_slice(&vbuf);
            (
                kind,
                RawSpan {
                    off,
                    len: vbuf.len() as u32,
                    in_arena: true,
                },
                bval,
            )
        } else {
            let mut raw_end = v_start;
            while raw_end < pos && !matches!(raw[raw_end], b'\r' | b'\n' | b'#' | b';') {
                raw_end += 1;
            }
            let _ = validate_utf8_at(&raw[v_start..raw_end], v_start)?;
            let (trimmed, toff) = trim_horiz_ws(&raw[v_start..raw_end], v_start);
            let (kind, bval) = classify_bare_scalar(trimmed);
            (
                kind,
                RawSpan {
                    off: toff as u32,
                    len: trimmed.len() as u32,
                    in_arena: false,
                },
                bval,
            )
        };

        let arena_ref: &[u8] = match doc.as_deref() {
            Some(d) => d.arena_slice(),
            None => &scratch_arena,
        };
        tree.upsert_leaf(cur_sec, vkind, kspan, vspan, vbool, (raw, arena_ref))?;
    }

    if let Some(d) = doc {
        tree.emit_into(d);
    }
    Ok(())
}

/// Validates Git configuration (`gitconfig`) syntax in a single pass without building a DOM.
pub fn validate_gitconfig(raw: &[u8]) -> Result<()> {
    run_gitconfig(raw, None)
}

/// Parses Git configuration (`gitconfig`) text into `doc`.
pub fn parse_gitconfig_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_gitconfig(raw, Some(doc))
}

/// Serializes a [`Document`] into canonical `gitconfig` format.
pub fn write_doc_gitconfig(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    for sec in root.children() {
        if !sec.is_object() {
            continue;
        }
        out.push('[');
        if let Some((main, sub)) = sec.key().split_once('.') {
            out.push_str(main);
            out.push_str(" \"");
            for c in sub.chars() {
                if c == '\\' || c == '"' {
                    out.push('\\');
                }
                out.push(c);
            }
            out.push('"');
        } else {
            out.push_str(sec.key());
        }
        out.push_str("]\n");
        for kv in sec.children() {
            out.push('\t');
            out.push_str(kv.key());
            out.push_str(" = ");
            if kv.kind() == NodeKind::Bool {
                out.push_str(if kv.as_bool() == Some(true) {
                    "true"
                } else {
                    "false"
                });
            } else {
                let v = kv.text();
                let needs_quote = kv.kind() == NodeKind::String
                    && (v.contains([';', '#', '"', '\\', '\n', '\r', '\t', '\x08'])
                        || v.starts_with([' ', '\t'])
                        || v.ends_with([' ', '\t'])
                        || classify_bare_scalar(v.as_bytes()).0 != NodeKind::String);
                if needs_quote {
                    out.push('"');
                    for c in v.chars() {
                        match c {
                            '\\' => out.push_str("\\\\"),
                            '"' => out.push_str("\\\""),
                            '\n' => out.push_str("\\n"),
                            '\t' => out.push_str("\\t"),
                            '\x08' => out.push_str("\\b"),
                            _ => out.push(c),
                        }
                    }
                    out.push('"');
                } else {
                    out.push_str(v);
                }
            }
            out.push('\n');
        }
    }
}

#[inline]
fn valid_deb822_field_name(bytes: &[u8]) -> bool {
    !bytes.is_empty() && bytes.iter().all(|&b| (33..=126).contains(&b) && b != b':')
}

fn run_deb822<'a>(raw: &'a [u8], mut doc: Option<&mut Document<'a>>) -> Result<()> {
    Document::check_input_size(raw.len())?;
    let (_, bom) = strip_utf8_bom(raw);
    let root_idx = if let Some(d) = doc.as_deref_mut() {
        d.reset_for_input(raw, Format::Deb822, (raw.len() / 16) + 8);
        d.push_container(
            NodeKind::Array,
            TapeNode::NULL_IDX,
            RawSpan::default(),
            false,
            0,
            false,
        )
    } else {
        0
    };

    let level = Level::new();
    let end = raw.len();
    let mut pos = bom;
    let mut scratch = Vec::new();

    let peek_line = |at: usize| -> Result<Option<(&'a [u8], usize)>> {
        if at >= end {
            return Ok(None);
        }
        let rel = find_byte(level, &raw[at..], b'\n').unwrap_or(end - at);
        let mut ln = &raw[at..at + rel];
        let _ = validate_utf8_at(ln, at)?;
        let next = if at + rel < end { at + rel + 1 } else { end };
        if ln.last() == Some(&b'\r') {
            ln = &ln[..ln.len() - 1];
        }
        Ok(Some((ln, next)))
    };
    let is_blank = |ln: &[u8]| -> bool { ln.iter().all(|&b| matches!(b, b' ' | b'\t')) };

    while let Some((ln, next_pos)) = peek_line(pos)? {
        if ln.first() == Some(&b'#') || is_blank(ln) {
            pos = next_pos;
            continue;
        }
        let stanza_idx = doc.as_deref_mut().map_or(0, |d| {
            d.push_container(
                NodeKind::Object,
                root_idx,
                RawSpan::default(),
                false,
                0,
                false,
            )
        });

        while let Some((fln, fnext)) = peek_line(pos)? {
            let foff = pos;
            if fln.first() == Some(&b'#') {
                pos = fnext;
                continue;
            }
            if is_blank(fln) {
                pos = fnext;
                break;
            }
            if matches!(fln.first(), Some(b' ' | b'\t')) {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    foff,
                    "orphaned continuation line in deb822 stanza",
                ));
            }
            pos = fnext;
            let Some(sep) = fln.iter().position(|&b| b == b':') else {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    foff,
                    "missing ':' in deb822 field header",
                ));
            };
            let fname = &fln[..sep];
            if !valid_deb822_field_name(fname) {
                return Err(Error::new(
                    ErrorCode::InvalidSyntax,
                    foff,
                    "invalid deb822 field name",
                ));
            }
            let (fval, voff) = trim_horiz_ws(&fln[sep + 1..], foff + sep + 1);
            let mut folded = false;
            while let Some((cln, cnext)) = peek_line(pos)? {
                if cln.first() == Some(&b'#') {
                    pos = cnext;
                    continue;
                }
                if cln.is_empty() || is_blank(cln) || !matches!(cln[0], b' ' | b'\t') {
                    break;
                }
                if !folded {
                    scratch.clear();
                    scratch.extend_from_slice(fval);
                    folded = true;
                }
                scratch.push(b'\n');
                scratch.extend_from_slice(cln);
                pos = cnext;
            }
            if let Some(d) = doc.as_deref_mut() {
                let kspan = RawSpan {
                    off: foff as u32,
                    len: sep as u32,
                    in_arena: false,
                };
                let vspan = if folded {
                    d.append_arena(&scratch)
                } else {
                    RawSpan {
                        off: voff as u32,
                        len: fval.len() as u32,
                        in_arena: false,
                    }
                };
                d.push_leaf(NodeKind::String, stanza_idx, kspan, vspan, false);
            }
        }

        if let Some(d) = doc.as_deref_mut() {
            d.close_container(stanza_idx);
        }
    }

    if let Some(d) = doc {
        d.close_container(root_idx);
    }
    Ok(())
}

/// Validates Debian RFC 822 (`deb822`) stanzas in a single pass without building a DOM.
pub fn validate_deb822(raw: &[u8]) -> Result<()> {
    run_deb822(raw, None)
}

/// Parses Debian RFC 822 (`deb822`) stanzas into `doc` as a root array of stanza objects.
pub fn parse_deb822_into<'a>(doc: &mut Document<'a>, raw: &'a [u8]) -> Result<()> {
    run_deb822(raw, Some(doc))
}

fn write_deb822_stanza(stanza: Node<'_, '_>, out: &mut String) {
    for f in stanza.children() {
        out.push_str(f.key());
        out.push(':');
        let v = f.text();
        if !v.is_empty() && !v.starts_with('\n') {
            out.push(' ');
        }
        for (i, line) in v.split('\n').enumerate() {
            if i > 0 {
                out.push('\n');
                if !line.starts_with([' ', '\t']) {
                    out.push(' ');
                }
            }
            out.push_str(line);
        }
        out.push('\n');
    }
}

/// Serializes a [`Document`] into Debian RFC 822 (`deb822`) stanza text.
pub fn write_doc_deb822(doc: &Document<'_>, out: &mut String) {
    let Some(root) = doc.root() else {
        return;
    };
    if root.is_object() {
        write_deb822_stanza(root, out);
        return;
    }
    for (i, st) in root.children().enumerate() {
        if i > 0 {
            out.push('\n');
        }
        write_deb822_stanza(st, out);
    }
}
