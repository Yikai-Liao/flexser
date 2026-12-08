// SPDX-License-Identifier: MIT

//! Single authoritative 16-byte flat DOM [`TapeNode`], [`Document`], [`ValueSink`],
//! and 8-slot SWAR [`ScopeKeyGuard`] synchronized with C++ `core/{tape,dialect,block_engine}.hpp`.

use std::collections::HashSet;

use crate::core::error::{Error, ErrorCode, Result};

/// Supported wire formats in the unified Flexser single-engine runtime.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Format {
    /// Automatic format detection from magic bytes or leading lexical structure.
    Auto = 0,
    /// W3C XML 1.0 markup.
    Xml = 1,
    /// RFC 8259 JSON.
    Json = 2,
    /// TOML 1.0 configuration.
    Toml = 3,
    /// YAML 1.2 block/flow document.
    Yaml = 4,
    /// INI sectioned configuration.
    Ini = 5,
    /// `.env` shell environment bindings.
    Env = 6,
    /// BEP-0003 Bencode.
    Bencode = 7,
    /// Binary MessagePack.
    MsgPack = 8,
    /// Columnar binary / Arrow batch frame.
    Arrow = 9,
    /// Java `.properties` configuration.
    Properties = 10,
    /// Git configuration (`gitconfig`).
    GitConfig = 11,
    /// Debian RFC 822 stanza format (`deb822`).
    Deb822 = 12,
    /// RFC 4180 CSV tabular format.
    Csv = 13,
    /// ECMA-51 JSON5.
    Json5 = 14,
    /// Human JSON (`Hjson`).
    Hjson = 15,
    /// Standard MIDI File (`MThd` 1.0).
    Midi = 16,
    /// Portable Network Graphics (`PNG`).
    Png = 17,
    /// Free Lossless Audio Codec (`fLaC`).
    Flac = 18,
    /// Newline-Delimited JSON (`NDJSON`).
    Ndjson = 19,
    /// Lean 4 compacted `.olean` object-graph region (`v1`/`v2`/`v3`).
    Olean = 20,
}

/// Detects [`Format`] from magic headers or leading lexical tokens, matching C++ `detect_format`.
pub fn detect_format(mut src: &[u8]) -> Format {
    if (src.len() >= 6 && &src[..5] == b"olean" && matches!(src[5], 2 | 3))
        || src.starts_with(b"oleanfile!!!!!!!")
    {
        return Format::Olean;
    }
    if src.starts_with(b"\x89PNG\r\n\x1a\n") {
        return Format::Png;
    }
    if src.starts_with(b"fLaC") {
        return Format::Flac;
    }
    if src.starts_with(b"MThd") {
        return Format::Midi;
    }
    if src.starts_with(b"\xEF\xBB\xBF") {
        src = &src[3..];
    }
    let mut pos = 0usize;
    while pos < src.len() {
        while pos < src.len() && src[pos] <= 0x20 {
            pos += 1;
        }
        if pos >= src.len() {
            return Format::Json;
        }
        if src[pos] != b'#' && src[pos] != b';' {
            break;
        }
        match src[pos..].iter().position(|&b| b == b'\n') {
            Some(rel) => pos += rel + 1,
            None => return Format::Toml,
        }
    }
    let trimmed = trim_ascii(&src[pos..]);
    if trimmed.is_empty() || trimmed[0] == b'{' {
        return Format::Json;
    }
    if trimmed[0] == b'<' {
        return Format::Xml;
    }
    let first_line = match trimmed.iter().position(|&b| b == b'\n') {
        Some(nl) => trim_ascii(&trimmed[..nl]),
        None => trimmed,
    };
    if trimmed[0] == b'[' {
        if first_line.ends_with(b"]") && !first_line.contains(&b',') && trimmed.contains(&b'\n') {
            return Format::Toml;
        }
        return Format::Json;
    }
    if first_line == b"---" || first_line.starts_with(b"%YAML") || first_line.starts_with(b"%TAG") {
        return Format::Yaml;
    }
    if first_line.contains(&b'=') {
        Format::Toml
    } else {
        Format::Yaml
    }
}

#[inline]
fn trim_ascii(mut s: &[u8]) -> &[u8] {
    while let Some(&b) = s.first() {
        if b <= 0x20 {
            s = &s[1..];
        } else {
            break;
        }
    }
    while let Some(&b) = s.last() {
        if b <= 0x20 {
            s = &s[..s.len() - 1];
        } else {
            break;
        }
    }
    s
}

/// Tag of a 16-byte [`TapeNode`] record, matching C++ `flexser::NodeKind`.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NodeKind {
    /// Null / nil scalar.
    Null = 0,
    /// Boolean (`false` or `true`).
    Bool = 1,
    /// Exact signed 64-bit integer.
    Int64 = 2,
    /// IEEE-754 `f64` number.
    Float64 = 3,
    /// UTF-8 string stored in the document's string arena (`aux = start`, `payload = len`).
    String = 4,
    /// Preorder array header (`aux = element count`, `payload = subtree end index`).
    Array = 5,
    /// Preorder object header (`aux = pair count`, `payload = subtree end index`).
    Object = 6,
    /// Markup element header (`aux = child count`, `payload = subtree end index`, `meta = attr span`).
    Element = 7,
    /// Markup character data (`aux = start`, `payload = len`).
    Text = 8,
    /// Markup `CDATA` section (`aux = start`, `payload = len`).
    CData = 9,
    /// Markup comment (`aux = start`, `payload = len`).
    Comment = 10,
    /// Markup processing instruction (`aux = start`, `payload = len`).
    PI = 11,
    /// Local calendar date string (`YYYY-MM-DD`).
    Date = 12,
    /// Local wall-clock time string (`HH:MM:SS`).
    Time = 13,
    /// Local date-time string.
    LocalDateTime = 14,
    /// RFC 3339 offset date-time string.
    OffsetDateTime = 15,
    /// Raw zero-bloat binary slice stored in the document's byte arena (`aux = start`, `payload = len`).
    Bytes = 16,
}

/// Exact 16-byte preorder DOM tape record (`conformance/semantics.md`).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TapeNode {
    /// Discriminant tag.
    pub kind: NodeKind,
    /// Flags byte.
    pub flags: u8,
    /// 16-bit metadata (e.g. attribute index/count on `Element`).
    pub meta: u16,
    /// Auxiliary 32-bit field (arena byte offset or container child/pair count).
    pub aux: u32,
    /// 64-bit payload (`i64` bits, `f64` bits, byte length, or subtree end index).
    pub payload: u64,
}

const _: () = assert!(std::mem::size_of::<TapeNode>() == 16);

/// Heap-pinned preorder DOM document owning `16B` [`TapeNode`]s, a UTF-8 string arena, and a raw byte arena.
#[derive(Clone, Debug, Default)]
pub struct Document {
    nodes: Vec<TapeNode>,
    strings: Vec<u8>,
    bytes: Vec<u8>,
}

impl Document {
    /// Creates an empty [`Document`].
    #[inline]
    pub fn new() -> Self {
        Self::default()
    }

    /// Preorder slice of 16-byte [`TapeNode`]s.
    #[inline(always)]
    pub fn nodes(&self) -> &[TapeNode] {
        &self.nodes
    }

    /// Resolves the UTF-8 string of a string-backed [`TapeNode`].
    #[inline]
    pub fn string_of(&self, node: &TapeNode) -> Option<&str> {
        if !matches!(
            node.kind,
            NodeKind::String
                | NodeKind::Element
                | NodeKind::Text
                | NodeKind::CData
                | NodeKind::Comment
                | NodeKind::PI
                | NodeKind::Date
                | NodeKind::Time
                | NodeKind::LocalDateTime
                | NodeKind::OffsetDateTime
        ) {
            return None;
        }
        let start = node.aux as usize;
        let len = if node.kind == NodeKind::Element {
            node.meta as usize
        } else {
            node.payload as usize
        };
        let end = start.checked_add(len)?;
        std::str::from_utf8(self.strings.get(start..end)?).ok()
    }

    /// Resolves the raw byte slice of a [`NodeKind::Bytes`] node.
    #[inline]
    pub fn bytes_of(&self, node: &TapeNode) -> Option<&[u8]> {
        if node.kind != NodeKind::Bytes {
            return None;
        }
        let start = node.aux as usize;
        let end = start.checked_add(node.payload as usize)?;
        self.bytes.get(start..end)
    }

    /// Appends a scalar [`TapeNode`].
    #[inline]
    pub fn push_scalar(&mut self, kind: NodeKind, aux: u32, payload: u64) {
        self.nodes.push(TapeNode {
            kind,
            flags: 0,
            meta: 0,
            aux,
            payload,
        });
    }

    /// Appends a UTF-8 string node (`NodeKind::String` or text/temporal kind).
    #[inline]
    pub fn push_str_kind(&mut self, kind: NodeKind, s: &str) {
        let start = self.strings.len() as u32;
        self.strings.extend_from_slice(s.as_bytes());
        self.push_scalar(kind, start, s.len() as u64);
    }

    /// Appends a [`NodeKind::String`] leaf.
    #[inline]
    pub fn push_string(&mut self, s: &str) {
        self.push_str_kind(NodeKind::String, s);
    }

    /// Appends a zero-bloat [`NodeKind::Bytes`] leaf.
    #[inline]
    pub fn push_bytes(&mut self, raw: &[u8]) {
        let start = self.bytes.len() as u32;
        self.bytes.extend_from_slice(raw);
        self.push_scalar(NodeKind::Bytes, start, raw.len() as u64);
    }

    /// Opens a preorder container (`Array` or `Object`), returning its header index.
    #[inline]
    pub fn open_container(&mut self, kind: NodeKind) -> usize {
        let idx = self.nodes.len();
        self.push_scalar(kind, 0, 0);
        idx
    }

    /// Opens a [`NodeKind::Element`] container with tag `name`.
    #[inline]
    pub fn open_element(&mut self, name: &str) -> usize {
        let start = self.strings.len() as u32;
        self.strings.extend_from_slice(name.as_bytes());
        let idx = self.nodes.len();
        self.nodes.push(TapeNode {
            kind: NodeKind::Element,
            flags: 0,
            meta: name.len().min(u16::MAX as usize) as u16,
            aux: start,
            payload: 0,
        });
        idx
    }

    /// Finalizes a container opened by [`Self::open_container`] or [`Self::open_element`].
    #[inline]
    pub fn close_container(&mut self, idx: usize, count: u32) {
        let end = self.nodes.len() as u64;
        if self.nodes[idx].kind != NodeKind::Element {
            self.nodes[idx].aux = count;
        }
        self.nodes[idx].payload = end;
    }
}

/// Unified streaming sink shared by all Flexser text and binary engines (mirroring C++ `ScopedValueSink`).
pub trait ValueSink {
    /// Emits `null`.
    fn on_null(&mut self) -> Result<()>;
    /// Emits boolean `v`.
    fn on_bool(&mut self, v: bool) -> Result<()>;
    /// Emits signed 64-bit integer `v`.
    fn on_i64(&mut self, v: i64) -> Result<()>;
    /// Emits IEEE-754 `f64` value `v`.
    fn on_f64(&mut self, v: f64) -> Result<()>;
    /// Emits UTF-8 string `s`.
    fn on_str(&mut self, s: &str) -> Result<()>;
    /// Emits raw binary payload `b` (`NodeKind::Bytes`).
    fn on_bytes(&mut self, b: &[u8]) -> Result<()>;
    /// Emits object key `k` before its value.
    fn on_key(&mut self, k: &str) -> Result<()>;
    /// Opens an array scope, returning an opaque token for [`Self::end_array`].
    fn begin_array(&mut self) -> Result<usize>;
    /// Closes an array scope with `count` elements.
    fn end_array(&mut self, tok: usize, count: u32) -> Result<()>;
    /// Opens an object scope, returning an opaque token for [`Self::end_object`].
    fn begin_object(&mut self) -> Result<usize>;
    /// Closes an object scope with `pairs` key-value entries.
    fn end_object(&mut self, tok: usize, pairs: u32) -> Result<()>;
}

/// Zero-allocation syntax/integrity validation sink (`0` DOM nodes allocated).
#[derive(Clone, Copy, Debug, Default)]
pub struct ValidateSink;

impl ValueSink for ValidateSink {
    #[inline(always)]
    fn on_null(&mut self) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn on_bool(&mut self, _: bool) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn on_i64(&mut self, _: i64) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn on_f64(&mut self, _: f64) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn on_str(&mut self, _: &str) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn on_bytes(&mut self, _: &[u8]) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn on_key(&mut self, _: &str) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn begin_array(&mut self) -> Result<usize> {
        Ok(0)
    }
    #[inline(always)]
    fn end_array(&mut self, _: usize, _: u32) -> Result<()> {
        Ok(())
    }
    #[inline(always)]
    fn begin_object(&mut self) -> Result<usize> {
        Ok(0)
    }
    #[inline(always)]
    fn end_object(&mut self, _: usize, _: u32) -> Result<()> {
        Ok(())
    }
}

/// Preorder 16-byte [`Document`] builder sink.
#[derive(Debug)]
pub struct TapeSink<'a> {
    /// Target document.
    pub doc: &'a mut Document,
}

impl<'a> TapeSink<'a> {
    /// Wraps `doc` in a [`TapeSink`].
    #[inline]
    pub fn new(doc: &'a mut Document) -> Self {
        Self { doc }
    }
}

impl ValueSink for TapeSink<'_> {
    #[inline]
    fn on_null(&mut self) -> Result<()> {
        self.doc.push_scalar(NodeKind::Null, 0, 0);
        Ok(())
    }
    #[inline]
    fn on_bool(&mut self, v: bool) -> Result<()> {
        self.doc.push_scalar(NodeKind::Bool, 0, u64::from(v));
        Ok(())
    }
    #[inline]
    fn on_i64(&mut self, v: i64) -> Result<()> {
        self.doc.push_scalar(NodeKind::Int64, 0, v as u64);
        Ok(())
    }
    #[inline]
    fn on_f64(&mut self, v: f64) -> Result<()> {
        self.doc.push_scalar(NodeKind::Float64, 0, v.to_bits());
        Ok(())
    }
    #[inline]
    fn on_str(&mut self, s: &str) -> Result<()> {
        self.doc.push_string(s);
        Ok(())
    }
    #[inline]
    fn on_bytes(&mut self, b: &[u8]) -> Result<()> {
        self.doc.push_bytes(b);
        Ok(())
    }
    #[inline]
    fn on_key(&mut self, k: &str) -> Result<()> {
        self.doc.push_string(k);
        Ok(())
    }
    #[inline]
    fn begin_array(&mut self) -> Result<usize> {
        Ok(self.doc.open_container(NodeKind::Array))
    }
    #[inline]
    fn end_array(&mut self, tok: usize, count: u32) -> Result<()> {
        self.doc.close_container(tok, count);
        Ok(())
    }
    #[inline]
    fn begin_object(&mut self) -> Result<usize> {
        Ok(self.doc.open_container(NodeKind::Object))
    }
    #[inline]
    fn end_object(&mut self, tok: usize, pairs: u32) -> Result<()> {
        self.doc.close_container(tok, pairs);
        Ok(())
    }
}

/// 8-slot SWAR `head8` inline key deduplicator with automatic hash promotion (`core/block_engine.hpp`).
#[derive(Default)]
pub struct ScopeKeyGuard {
    inline_slots: [(u64, usize); 8],
    inline_tails: [String; 8],
    count: usize,
    promoted: Option<HashSet<String>>,
}

impl ScopeKeyGuard {
    /// Creates an empty scope guard (`0` heap allocations for `<= 8` short keys).
    #[inline]
    pub fn new() -> Self {
        Self::default()
    }

    /// Inserts `key`, returning `Err(DuplicateKey)` at `offset` if already present in this scope.
    pub fn insert_unique(&mut self, key: &str, offset: usize) -> Result<()> {
        if let Some(ref mut set) = self.promoted {
            if !set.insert(key.to_owned()) {
                return Err(Error::new(ErrorCode::DuplicateKey, offset));
            }
            return Ok(());
        }
        let kb = key.as_bytes();
        let head8 = pack_first8(kb);
        for i in 0..self.count {
            if self.inline_slots[i] == (head8, kb.len())
                && (kb.len() <= 8 || self.inline_tails[i].as_bytes() == &kb[8..])
            {
                return Err(Error::new(ErrorCode::DuplicateKey, offset));
            }
        }
        if self.count < 8 {
            let idx = self.count;
            self.inline_slots[idx] = (head8, kb.len());
            if kb.len() > 8 {
                self.inline_tails[idx] = String::from_utf8_lossy(&kb[8..]).into_owned();
            }
            self.count += 1;
            return Ok(());
        }
        let mut set = HashSet::with_capacity(16);
        for i in 0..8 {
            let (h, len) = self.inline_slots[i];
            let hb = h.to_le_bytes();
            let mut s = Vec::with_capacity(len);
            s.extend_from_slice(&hb[..len.min(8)]);
            if len > 8 {
                s.extend_from_slice(self.inline_tails[i].as_bytes());
            }
            let _ = set.insert(String::from_utf8_lossy(&s).into_owned());
        }
        if !set.insert(key.to_owned()) {
            return Err(Error::new(ErrorCode::DuplicateKey, offset));
        }
        self.promoted = Some(set);
        Ok(())
    }
}

#[inline]
fn pack_first8(b: &[u8]) -> u64 {
    let mut arr = [0u8; 8];
    let n = b.len().min(8);
    arr[..n].copy_from_slice(&b[..n]);
    u64::from_le_bytes(arr)
}
