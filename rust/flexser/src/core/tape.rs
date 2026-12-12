// SPDX-License-Identifier: MIT

//! Single authoritative 16-byte zero-copy preorder DOM [`TapeNode`], [`Document`], [`Node`],
//! and generation-stamped open-addressing [`ScopedKeyTable`] synchronized bit-for-bit with
//! C++20 `core/{tape,document,staging}.hpp`.

use std::borrow::Cow;

use crate::core::error::{Error, ErrorCode, Result};
use crate::core::simd_scan::strip_utf8_bom;

/// Supported wire formats in the unified Flexser runtime, synchronized with C++ `flexser::Format`.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Format {
    /// Automatic format detection from leading lexical structure.
    Auto = 0,
    /// Strict W3C XML 1.0 Fifth Edition markup.
    Xml = 1,
    /// Strict RFC 8259 JSON.
    Json = 2,
    /// TOML v1.0.0 configuration.
    Toml = 3,
    /// YAML 1.2.2 document.
    Yaml = 4,
    /// INI sectioned configuration.
    Ini = 5,
    /// `.env` shell environment bindings.
    Env = 6,
    /// Canonical BEP-0003 Bencode.
    Bencode = 7,
    /// Binary MessagePack.
    MsgPack = 8,
    /// Apache Arrow C Data Interface columnar batch.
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
    /// Newline-Delimited JSON (`NDJSON`).
    Ndjson = 16,
}

/// Detects [`Format`] from leading lexical structure, synchronized with C++ `flexser::detect_format`.
pub fn detect_format(raw: &[u8]) -> Format {
    let (src, _) = strip_utf8_bom(raw);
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

/// Tag of a 16-byte [`TapeNode`] record, matching C++ `flexser::NodeKind` discriminants 1-to-1.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NodeKind {
    /// Null / nil scalar.
    Null = 0,
    /// Boolean (`false` or `true`).
    Bool = 1,
    /// Exact integer span.
    Int = 2,
    /// Floating-point numeric span.
    Float = 3,
    /// UTF-8 string slice (borrowed from input or unescaped in arena).
    String = 4,
    /// Preorder key-value object container (`val_or_end = subtree end index`).
    Object = 5,
    /// Preorder sequence container (`val_or_end = subtree end index`).
    Array = 6,
    /// Markup element container (`val_or_end = subtree end index`).
    Element = 7,
    /// Markup character data.
    Text = 8,
    /// Markup `CDATA` section.
    CData = 9,
    /// Markup comment.
    Comment = 10,
    /// Markup processing instruction.
    PI = 11,
    /// Local calendar date (`YYYY-MM-DD`).
    Date = 12,
    /// Local wall-clock time (`HH:MM:SS`).
    Time = 13,
    /// Local date-time.
    LocalDateTime = 14,
    /// RFC 3339 offset date-time.
    OffsetDateTime = 15,
    /// Raw binary byte slice (borrowed from input or arena).
    Bytes = 16,
}

impl NodeKind {
    #[inline(always)]
    const fn from_u32(v: u32) -> Self {
        match v & 0x1F {
            0 => Self::Null,
            1 => Self::Bool,
            2 => Self::Int,
            3 => Self::Float,
            4 => Self::String,
            5 => Self::Object,
            6 => Self::Array,
            7 => Self::Element,
            8 => Self::Text,
            9 => Self::CData,
            10 => Self::Comment,
            11 => Self::PI,
            12 => Self::Date,
            13 => Self::Time,
            14 => Self::LocalDateTime,
            15 => Self::OffsetDateTime,
            _ => Self::Bytes,
        }
    }
}

/// Sidecar length entry for keys (`> 1022B`), values (`> 16382B`), or arena-packed XML attributes.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OverflowSpan {
    /// Index of the owning [`TapeNode`].
    pub node_idx: u32,
    /// Full key byte length.
    pub key_len: u32,
    /// Full value byte length (or arena block offset for escaped XML attributes).
    pub val_len: u32,
}

/// Exact 16-byte single-node-per-KV preorder DOM record matching C++ `flexser::TapeNode`.
#[repr(C, align(16))]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TapeNode {
    key_or_len: u32,
    meta: u32,
    val_or_end: u32,
    parent: u32,
}

const _: () = assert!(std::mem::size_of::<TapeNode>() == 16);
const _: () = assert!(std::mem::align_of::<TapeNode>() == 16);

impl TapeNode {
    /// Sentinel parent/node index representing no node.
    pub const NULL_IDX: u32 = 0xFFFF_FFFF;
    /// Maximum key length packed inline inside `meta` (10 bits, `0x3FE = 1022`).
    pub const MAX_INLINE_KEY: u32 = 0x3FE;
    /// Maximum value/attribute length packed inline inside `meta` (14 bits, `0x3FFE = 16382`).
    pub const MAX_INLINE_VAL: u32 = 0x3FFE;

    pub(crate) const KEY_SENTINEL: u32 = 0x3FF;
    pub(crate) const VAL_SENTINEL: u32 = 0x3FFF;

    const KIND_MASK: u32 = 0x1F;
    const ATTRS_OR_BOOL_FLAG: u32 = 0x20;
    const KEY_ARENA_FLAG: u32 = 0x40;
    const VAL_ARENA_FLAG: u32 = 0x80;
    const KEY_LEN_SHIFT: u32 = 8;
    const VAL_LEN_SHIFT: u32 = 18;
    const CONTAINER_KIND_MASK: u32 = (1u32 << (NodeKind::Object as u32))
        | (1u32 << (NodeKind::Array as u32))
        | (1u32 << (NodeKind::Element as u32));

    /// Node discriminant.
    #[inline(always)]
    pub const fn kind(self) -> NodeKind {
        NodeKind::from_u32(self.meta & Self::KIND_MASK)
    }

    /// Returns `true` for `Object`, `Array`, and `Element` containers.
    #[inline(always)]
    pub const fn is_container(self) -> bool {
        ((Self::CONTAINER_KIND_MASK >> (self.meta & Self::KIND_MASK)) & 1) != 0
    }

    /// Boolean payload when `kind() == NodeKind::Bool`.
    #[inline(always)]
    pub const fn bool_val(self) -> bool {
        (self.meta & Self::ATTRS_OR_BOOL_FLAG) != 0
    }

    /// Returns `true` when an `Element` carries one or more XML attributes.
    #[inline(always)]
    pub const fn has_attrs(self) -> bool {
        (self.meta & Self::ATTRS_OR_BOOL_FLAG) != 0
    }

    /// Returns `true` when the key slice lives in `Document`'s unescape arena rather than `src`.
    #[inline(always)]
    pub const fn has_key_in_arena(self) -> bool {
        (self.meta & Self::KEY_ARENA_FLAG) != 0
    }

    /// Returns `true` when the value slice lives in `Document`'s unescape arena rather than `src`.
    #[inline(always)]
    pub const fn has_val_in_arena(self) -> bool {
        (self.meta & Self::VAL_ARENA_FLAG) != 0
    }

    /// Returns `true` when an `Element`'s attributes were unescaped into `Document`'s arena.
    #[inline(always)]
    pub const fn has_arena_attrs(self) -> bool {
        matches!(self.kind(), NodeKind::Element) && (self.meta & Self::VAL_ARENA_FLAG) != 0
    }

    /// Returns `true` when this node carries a non-empty object key or element tag name.
    #[inline(always)]
    pub const fn has_key(self) -> bool {
        self.raw_key_len() > 0
    }

    /// Parent node index (or [`Self::NULL_IDX`] on the root node).
    #[inline(always)]
    pub const fn parent_idx(self) -> u32 {
        self.parent
    }

    /// Exclusive preorder end index for containers, or raw byte offset for leaves.
    #[inline(always)]
    pub const fn val_or_end(self) -> u32 {
        self.val_or_end
    }

    #[inline(always)]
    pub(crate) const fn key_off(self) -> u32 {
        self.key_or_len
    }

    #[inline(always)]
    pub(crate) const fn raw_key_len(self) -> u32 {
        (self.meta >> Self::KEY_LEN_SHIFT) & Self::KEY_SENTINEL
    }

    #[inline(always)]
    pub(crate) const fn raw_val_len(self) -> u32 {
        (self.meta >> Self::VAL_LEN_SHIFT) & Self::VAL_SENTINEL
    }

    #[inline(always)]
    pub(crate) const fn set_subtree_end(&mut self, end_idx: u32) {
        self.val_or_end = end_idx;
    }

    #[inline(always)]
    pub(crate) const fn make_container(
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        provisional_end: u32,
        has_attrs: bool,
        packed_attr_len: u32,
        arena_attrs: bool,
    ) -> Self {
        let flags = (kind as u32)
            | if has_attrs {
                Self::ATTRS_OR_BOOL_FLAG
            } else {
                0
            }
            | if key.in_arena {
                Self::KEY_ARENA_FLAG
            } else {
                0
            }
            | if arena_attrs { Self::VAL_ARENA_FLAG } else { 0 }
            | (key.len << Self::KEY_LEN_SHIFT)
            | (packed_attr_len << Self::VAL_LEN_SHIFT);
        Self {
            key_or_len: key.off,
            meta: flags,
            val_or_end: provisional_end,
            parent,
        }
    }

    #[inline(always)]
    pub(crate) const fn make_leaf(
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        val: RawSpan,
        bool_true: bool,
    ) -> Self {
        let flags = (kind as u32)
            | if bool_true {
                Self::ATTRS_OR_BOOL_FLAG
            } else {
                0
            }
            | if key.in_arena {
                Self::KEY_ARENA_FLAG
            } else {
                0
            }
            | if val.in_arena {
                Self::VAL_ARENA_FLAG
            } else {
                0
            }
            | (key.len << Self::KEY_LEN_SHIFT)
            | (val.len << Self::VAL_LEN_SHIFT);
        Self {
            key_or_len: key.off,
            meta: flags,
            val_or_end: val.off,
            parent,
        }
    }
}

/// Raw key or value span descriptor pointing either into the input buffer or into `arena`.
#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct RawSpan {
    pub(crate) off: u32,
    pub(crate) len: u32,
    pub(crate) in_arena: bool,
}

/// Zero-copy preorder DOM document borrowing `&'a [u8]` directly for all unescaped slices.
#[derive(Clone, Debug)]
pub struct Document<'a> {
    src: Cow<'a, [u8]>,
    nodes: Vec<TapeNode>,
    arena: Vec<u8>,
    overflows: Vec<OverflowSpan>,
    format: Format,
}

impl Default for Document<'_> {
    fn default() -> Self {
        Self::new()
    }
}

impl<'a> Document<'a> {
    /// Creates an empty [`Document`].
    #[inline]
    pub fn new() -> Self {
        Self {
            src: Cow::Borrowed(&[]),
            nodes: Vec::new(),
            arena: Vec::new(),
            overflows: Vec::new(),
            format: Format::Auto,
        }
    }

    /// Promotes a borrowed [`Document<'a>`] into a self-contained [`Document<'static>`]
    /// without rewriting any `TapeNode` byte offsets.
    pub fn into_owned(self) -> Document<'static> {
        Document {
            src: Cow::Owned(self.src.into_owned()),
            nodes: self.nodes,
            arena: self.arena,
            overflows: self.overflows,
            format: self.format,
        }
    }

    /// Wire [`Format`] recorded when this document was parsed.
    #[inline]
    pub fn format(&self) -> Format {
        self.format
    }

    /// Underlying input slice backing zero-copy spans.
    #[inline]
    pub fn raw_input(&self) -> &[u8] {
        &self.src
    }

    /// Flat preorder slice of 16-byte [`TapeNode`] records.
    #[inline]
    pub fn nodes(&self) -> &[TapeNode] {
        &self.nodes
    }

    /// Number of [`TapeNode`] records in the document.
    #[inline]
    pub fn node_count(&self) -> usize {
        self.nodes.len()
    }

    /// Bytes currently used in the auxiliary unescape arena (`0` when input has no escapes).
    #[inline]
    pub fn arena_bytes_used(&self) -> usize {
        self.arena.len()
    }

    /// Total active DOM bytes across `nodes`, `arena`, and `overflows`.
    #[inline]
    pub fn memory_bytes_used(&self) -> usize {
        self.nodes.len() * std::mem::size_of::<TapeNode>()
            + self.arena.len()
            + self.overflows.len() * std::mem::size_of::<OverflowSpan>()
    }

    /// Root [`Node`] handle, or `None` if the document is empty.
    #[inline]
    pub fn root(&self) -> Option<Node<'_, 'a>> {
        if self.nodes.is_empty() {
            None
        } else {
            Some(Node { doc: self, idx: 0 })
        }
    }

    #[inline]
    pub(crate) fn node_at(&self, idx: u32) -> Node<'_, 'a> {
        Node { doc: self, idx }
    }

    #[inline]
    pub(crate) fn check_input_size(len: usize) -> Result<()> {
        if len > (u32::MAX as usize) - 16 {
            Err(Error::new(
                ErrorCode::InputTooLarge,
                len,
                "input exceeds 32-bit TapeNode offset capacity",
            ))
        } else {
            Ok(())
        }
    }

    #[inline]
    pub(crate) fn reset_for_input(&mut self, src: &'a [u8], fmt: Format, est_nodes: usize) {
        self.src = Cow::Borrowed(src);
        self.nodes.clear();
        if self.nodes.capacity() < est_nodes {
            self.nodes.reserve(est_nodes - self.nodes.len());
        }
        self.arena.clear();
        self.overflows.clear();
        self.format = fmt;
    }

    #[inline]
    pub(crate) fn arena_slice(&self) -> &[u8] {
        &self.arena
    }

    #[inline]
    pub(crate) fn arena_mut(&mut self) -> &mut Vec<u8> {
        &mut self.arena
    }

    #[inline]
    pub(crate) fn append_arena(&mut self, bytes: &[u8]) -> RawSpan {
        let off = self.arena.len() as u32;
        self.arena.extend_from_slice(bytes);
        RawSpan {
            off,
            len: bytes.len() as u32,
            in_arena: true,
        }
    }

    #[inline]
    pub(crate) fn push_leaf(
        &mut self,
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        val: RawSpan,
        bool_true: bool,
    ) -> u32 {
        let idx = self.nodes.len() as u32;
        let mut kp = key.len;
        let mut vp = val.len;
        if kp > TapeNode::MAX_INLINE_KEY || vp > TapeNode::MAX_INLINE_VAL {
            if kp > TapeNode::MAX_INLINE_KEY {
                kp = TapeNode::KEY_SENTINEL;
            }
            if vp > TapeNode::MAX_INLINE_VAL {
                vp = TapeNode::VAL_SENTINEL;
            }
            self.overflows.push(OverflowSpan {
                node_idx: idx,
                key_len: key.len,
                val_len: val.len,
            });
        }
        self.nodes.push(TapeNode::make_leaf(
            kind,
            parent,
            RawSpan { len: kp, ..key },
            RawSpan { len: vp, ..val },
            bool_true,
        ));
        idx
    }

    #[inline]
    pub(crate) fn push_container(
        &mut self,
        kind: NodeKind,
        parent: u32,
        key: RawSpan,
        has_attrs: bool,
        attr_len_or_arena_off: u32,
        arena_attrs: bool,
    ) -> u32 {
        let idx = self.nodes.len() as u32;
        let mut kp = key.len;
        let mut ap = if has_attrs && !arena_attrs {
            attr_len_or_arena_off
        } else {
            0
        };
        if arena_attrs {
            if kp > TapeNode::MAX_INLINE_KEY {
                kp = TapeNode::KEY_SENTINEL;
            }
            self.overflows.push(OverflowSpan {
                node_idx: idx,
                key_len: key.len,
                val_len: attr_len_or_arena_off,
            });
            ap = 0;
        } else if kp > TapeNode::MAX_INLINE_KEY || ap > TapeNode::MAX_INLINE_VAL {
            if kp > TapeNode::MAX_INLINE_KEY {
                kp = TapeNode::KEY_SENTINEL;
            }
            if ap > TapeNode::MAX_INLINE_VAL {
                ap = TapeNode::VAL_SENTINEL;
            }
            self.overflows.push(OverflowSpan {
                node_idx: idx,
                key_len: key.len,
                val_len: attr_len_or_arena_off,
            });
        }
        self.nodes.push(TapeNode::make_container(
            kind,
            parent,
            RawSpan { len: kp, ..key },
            idx + 1,
            has_attrs,
            ap,
            arena_attrs,
        ));
        idx
    }

    #[inline]
    pub(crate) fn close_container(&mut self, idx: u32) {
        let end = self.nodes.len() as u32;
        self.nodes[idx as usize].set_subtree_end(end);
    }

    fn find_overflow(&self, node_idx: u32) -> Option<&OverflowSpan> {
        let pos = self
            .overflows
            .binary_search_by_key(&node_idx, |ov| ov.node_idx)
            .ok()?;
        self.overflows.get(pos)
    }

    #[inline]
    fn resolve_key_len(&self, idx: u32, node: TapeNode) -> u32 {
        let kl = node.raw_key_len();
        if kl != TapeNode::KEY_SENTINEL {
            kl
        } else {
            self.find_overflow(idx).map_or(0, |ov| ov.key_len)
        }
    }

    #[inline]
    fn resolve_val_len(&self, idx: u32, node: TapeNode) -> u32 {
        let vl = node.raw_val_len();
        if vl != TapeNode::VAL_SENTINEL {
            vl
        } else {
            self.find_overflow(idx).map_or(0, |ov| ov.val_len)
        }
    }

    #[inline]
    fn key_bytes(&self, idx: u32) -> &[u8] {
        let n = self.nodes[idx as usize];
        let klen = self.resolve_key_len(idx, n) as usize;
        if klen == 0 {
            return &[];
        }
        let off = n.key_off() as usize;
        let base: &[u8] = if n.has_key_in_arena() {
            &self.arena
        } else {
            &self.src
        };
        &base[off..off + klen]
    }

    #[inline]
    fn leaf_bytes(&self, idx: u32) -> &[u8] {
        let n = self.nodes[idx as usize];
        let vlen = self.resolve_val_len(idx, n) as usize;
        if vlen == 0 {
            return if n.kind() == NodeKind::Bool {
                if n.bool_val() { b"true" } else { b"false" }
            } else {
                &[]
            };
        }
        let off = n.val_or_end() as usize;
        let base: &[u8] = if n.has_val_in_arena() {
            &self.arena
        } else {
            &self.src
        };
        &base[off..off + vlen]
    }
}

/// Lightweight `(doc, idx)` cursor over a [`Document`]'s 16-byte preorder tape.
#[derive(Clone, Copy, Debug)]
pub struct Node<'doc, 'a> {
    doc: &'doc Document<'a>,
    idx: u32,
}

impl<'doc, 'a> Node<'doc, 'a> {
    /// Preorder index of this node inside [`Document::nodes`].
    #[inline]
    pub const fn index(self) -> u32 {
        self.idx
    }

    #[inline]
    fn raw(self) -> TapeNode {
        self.doc.nodes[self.idx as usize]
    }

    /// Discriminant tag of this node.
    #[inline]
    pub fn kind(self) -> NodeKind {
        self.raw().kind()
    }

    /// Returns `true` for `Object`, `Array`, and `Element` containers.
    #[inline]
    pub fn is_container(self) -> bool {
        self.raw().is_container()
    }

    /// Returns `true` when `kind() == NodeKind::Object`.
    #[inline]
    pub fn is_object(self) -> bool {
        self.kind() == NodeKind::Object
    }

    /// Returns `true` when `kind() == NodeKind::Array`.
    #[inline]
    pub fn is_array(self) -> bool {
        self.kind() == NodeKind::Array
    }

    /// Returns `true` when `kind() == NodeKind::Element`.
    #[inline]
    pub fn is_element(self) -> bool {
        self.kind() == NodeKind::Element
    }

    /// Returns `true` when `kind() == NodeKind::Null`.
    #[inline]
    pub fn is_null(self) -> bool {
        self.kind() == NodeKind::Null
    }

    /// Object member key or XML element tag name (`""` if unnamed).
    #[inline]
    pub fn key(self) -> &'doc str {
        std::str::from_utf8(self.doc.key_bytes(self.idx)).unwrap_or("")
    }

    /// Alias for [`Self::key`] on XML elements.
    #[inline]
    pub fn name(self) -> &'doc str {
        self.key()
    }

    /// Raw leaf text (`""` on containers).
    #[inline]
    pub fn text(self) -> &'doc str {
        if self.is_container() {
            return "";
        }
        std::str::from_utf8(self.doc.leaf_bytes(self.idx)).unwrap_or("")
    }

    /// UTF-8 string value for string/text/temporal leaves.
    #[inline]
    pub fn as_str(self) -> Option<&'doc str> {
        match self.kind() {
            NodeKind::String
            | NodeKind::Text
            | NodeKind::CData
            | NodeKind::Comment
            | NodeKind::PI
            | NodeKind::Date
            | NodeKind::Time
            | NodeKind::LocalDateTime
            | NodeKind::OffsetDateTime => std::str::from_utf8(self.doc.leaf_bytes(self.idx)).ok(),
            _ => None,
        }
    }

    /// Raw binary slice for [`NodeKind::Bytes`] or string leaves.
    #[inline]
    pub fn as_bytes(self) -> Option<&'doc [u8]> {
        if self.is_container() {
            None
        } else {
            Some(self.doc.leaf_bytes(self.idx))
        }
    }

    /// Boolean value when `kind() == NodeKind::Bool`.
    #[inline]
    pub fn as_bool(self) -> Option<bool> {
        (self.kind() == NodeKind::Bool).then(|| self.raw().bool_val())
    }

    /// Parses an integer leaf as `i64` (supporting decimal, `_` separators, and `0x`/`0o`/`0b`).
    #[inline]
    pub fn as_i64(self) -> Option<i64> {
        if self.kind() != NodeKind::Int {
            return None;
        }
        let s = self.text();
        if let Ok(v) = s.parse::<i64>() {
            return Some(v);
        }
        parse_radix_or_sep_i64(s)
    }

    /// Parses an integer leaf as `u64` (supporting decimal, `_` separators, and `0x`/`0o`/`0b`).
    #[inline]
    pub fn as_u64(self) -> Option<u64> {
        if self.kind() != NodeKind::Int {
            return None;
        }
        let s = self.text();
        if let Ok(v) = s.parse::<u64>() {
            return Some(v);
        }
        parse_radix_or_sep_u64(s)
    }

    /// Parses a numeric leaf (`Int` or `Float`) as `f64`.
    #[inline]
    pub fn as_f64(self) -> Option<f64> {
        if !matches!(self.kind(), NodeKind::Int | NodeKind::Float) {
            return None;
        }
        let s = self.text();
        if let Ok(v) = s.parse::<f64>() {
            return Some(v);
        }
        parse_extended_f64(s, self.kind())
    }

    /// Next sibling node in O(1) via container `val_or_end` subtree skip.
    #[inline]
    pub fn next_sibling(self) -> Option<Self> {
        let n = self.raw();
        if n.parent_idx() == TapeNode::NULL_IDX {
            return None;
        }
        let next_idx = if n.is_container() {
            n.val_or_end()
        } else {
            self.idx + 1
        };
        let parent_end = self.doc.nodes[n.parent_idx() as usize].val_or_end();
        (next_idx < parent_end).then_some(Self {
            doc: self.doc,
            idx: next_idx,
        })
    }

    /// Iterator over direct children of this container.
    #[inline]
    pub fn children(self) -> ChildIter<'doc, 'a> {
        let n = self.raw();
        if !n.is_container() {
            return ChildIter {
                doc: self.doc,
                cur: 0,
                end: 0,
            };
        }
        ChildIter {
            doc: self.doc,
            cur: self.idx + 1,
            end: n.val_or_end(),
        }
    }

    /// Direct child count.
    #[inline]
    pub fn len(self) -> usize {
        self.children().count()
    }

    /// Returns `true` when this container has zero direct children.
    #[inline]
    pub fn is_empty(self) -> bool {
        self.children().next().is_none()
    }

    /// Looks up a direct child by object key or XML element tag name.
    pub fn get(self, target_key: &str) -> Option<Self> {
        let tb = target_key.as_bytes();
        self.children().find(|ch| self.doc.key_bytes(ch.idx) == tb)
    }

    /// Looks up the `index`-th direct child.
    pub fn at(self, index: usize) -> Option<Self> {
        self.children().nth(index)
    }

    /// Iterator over XML element attributes (`(name, value)`), allocating zero bytes on unescaped tags.
    pub fn attributes(self) -> AttributeIter<'doc> {
        let n = self.raw();
        if n.kind() != NodeKind::Element || !n.has_attrs() {
            return AttributeIter::Empty;
        }
        if n.has_arena_attrs() {
            let Some(ov) = self.doc.find_overflow(self.idx) else {
                return AttributeIter::Empty;
            };
            let off = ov.val_len as usize;
            let count =
                u32::from_le_bytes(self.doc.arena[off..off + 4].try_into().unwrap_or([0; 4]));
            AttributeIter::Arena {
                arena: &self.doc.arena,
                cursor: off + 4,
                remaining: count,
            }
        } else {
            let klen = self.doc.resolve_key_len(self.idx, n) as usize;
            let alen = self.doc.resolve_val_len(self.idx, n) as usize;
            let start = (n.key_off() as usize) + klen;
            AttributeIter::Raw {
                raw: &self.doc.src[start..start + alen],
                pos: 0,
            }
        }
    }

    /// Looks up an XML attribute value by `attr_name`.
    pub fn attr(self, attr_name: &str) -> Option<&'doc str> {
        self.attributes()
            .find_map(|(k, v)| (k == attr_name).then_some(v))
    }
}

/// Iterator over direct children of a container [`Node`].
#[derive(Clone, Copy, Debug)]
pub struct ChildIter<'doc, 'a> {
    doc: &'doc Document<'a>,
    cur: u32,
    end: u32,
}

impl<'doc, 'a> Iterator for ChildIter<'doc, 'a> {
    type Item = Node<'doc, 'a>;

    #[inline]
    fn next(&mut self) -> Option<Self::Item> {
        if self.cur >= self.end {
            return None;
        }
        let idx = self.cur;
        let n = self.doc.nodes[idx as usize];
        self.cur = if n.is_container() {
            n.val_or_end()
        } else {
            idx + 1
        };
        Some(Node { doc: self.doc, idx })
    }
}

/// Zero-allocation iterator over raw or arena-unescaped XML element attributes.
#[derive(Clone, Copy, Debug)]
pub enum AttributeIter<'doc> {
    /// No attributes present.
    Empty,
    /// Zero-copy raw attribute slice inside `Document::raw_input`.
    Raw {
        /// Raw attribute span between element name and `>` / `/>`.
        raw: &'doc [u8],
        /// Current cursor offset.
        pos: usize,
    },
    /// Arena-packed unescaped attribute records (`[u32 nlen][u32 vlen][name][value]...`).
    Arena {
        /// Reference to `Document` arena.
        arena: &'doc [u8],
        /// Current byte offset in `arena`.
        cursor: usize,
        /// Remaining attributes to yield.
        remaining: u32,
    },
}

impl<'doc> Iterator for AttributeIter<'doc> {
    type Item = (&'doc str, &'doc str);

    fn next(&mut self) -> Option<Self::Item> {
        match self {
            Self::Empty => None,
            Self::Raw { raw, pos } => {
                while *pos < raw.len() && matches!(raw[*pos], b' ' | b'\t' | b'\n' | b'\r') {
                    *pos += 1;
                }
                if *pos >= raw.len() || matches!(raw[*pos], b'/' | b'>') {
                    return None;
                }
                let ns = *pos;
                while *pos < raw.len() && !matches!(raw[*pos], b'=' | b' ' | b'\t' | b'\n' | b'\r')
                {
                    *pos += 1;
                }
                let name = std::str::from_utf8(&raw[ns..*pos]).ok()?;
                while *pos < raw.len() && matches!(raw[*pos], b' ' | b'\t' | b'\n' | b'\r') {
                    *pos += 1;
                }
                if *pos >= raw.len() || raw[*pos] != b'=' {
                    return None;
                }
                *pos += 1;
                while *pos < raw.len() && matches!(raw[*pos], b' ' | b'\t' | b'\n' | b'\r') {
                    *pos += 1;
                }
                let q = *raw.get(*pos)?;
                if q != b'"' && q != b'\'' {
                    return None;
                }
                *pos += 1;
                let vs = *pos;
                let rel_end = raw[vs..].iter().position(|&b| b == q)?;
                let val = std::str::from_utf8(&raw[vs..vs + rel_end]).ok()?;
                *pos = vs + rel_end + 1;
                Some((name, val))
            }
            Self::Arena {
                arena,
                cursor,
                remaining,
            } => {
                if *remaining == 0 {
                    return None;
                }
                *remaining -= 1;
                let nlen =
                    u32::from_le_bytes(arena[*cursor..*cursor + 4].try_into().ok()?) as usize;
                let vlen =
                    u32::from_le_bytes(arena[*cursor + 4..*cursor + 8].try_into().ok()?) as usize;
                *cursor += 8;
                let name = std::str::from_utf8(&arena[*cursor..*cursor + nlen]).ok()?;
                *cursor += nlen;
                let val = std::str::from_utf8(&arena[*cursor..*cursor + vlen]).ok()?;
                *cursor += vlen;
                Some((name, val))
            }
        }
    }
}

#[derive(Clone, Copy, Default)]
struct KeyEntry {
    hash: u64,
    first8: u64,
    off: u32,
    len: u32,
    epoch: u32,
}

/// Generation-stamped open-addressing key deduplication table (`stria`-aligned, zero `HashSet`).
pub struct ScopedKeyTable {
    slots: Vec<KeyEntry>,
    epoch: u32,
    used: usize,
}

impl Default for ScopedKeyTable {
    fn default() -> Self {
        Self::new()
    }
}

impl ScopedKeyTable {
    /// Creates a pre-sized [`ScopedKeyTable`] with 64 initial open-addressing slots.
    pub fn new() -> Self {
        Self {
            slots: vec![KeyEntry::default(); 64],
            epoch: 1,
            used: 0,
        }
    }

    /// Resets the table in O(1) by advancing the generation counter without zeroing slots.
    #[inline]
    pub fn reset(&mut self) {
        self.used = 0;
        self.epoch = self.epoch.wrapping_add(1);
        if self.epoch == 0 {
            for s in &mut self.slots {
                s.epoch = 0;
            }
            self.epoch = 1;
        }
    }

    /// Inserts `src[off..off+len]` into the current scope; returns `false` if already present.
    #[inline]
    pub fn insert_unique(&mut self, src: &[u8], off: usize, len: usize) -> bool {
        if (self.used + 1) * 2 > self.slots.len() {
            self.grow(src);
        }
        let key = &src[off..off + len];
        let first8 = pack_first8(key);
        let h = mix_key_hash(first8, key);
        let mask = self.slots.len() - 1;
        let mut idx = (h as usize) & mask;
        loop {
            let entry = self.slots[idx];
            if entry.epoch != self.epoch {
                self.slots[idx] = KeyEntry {
                    hash: h,
                    first8,
                    off: off as u32,
                    len: len as u32,
                    epoch: self.epoch,
                };
                self.used += 1;
                return true;
            }
            if entry.hash == h
                && entry.len as usize == len
                && entry.first8 == first8
                && (len <= 8 || &src[entry.off as usize..entry.off as usize + len] == key)
            {
                return false;
            }
            idx = (idx + 1) & mask;
        }
    }

    fn grow(&mut self, _src: &[u8]) {
        let new_cap = (self.slots.len() * 2).max(64);
        let old_epoch = self.epoch;
        let old_slots = std::mem::replace(&mut self.slots, vec![KeyEntry::default(); new_cap]);
        let mask = new_cap - 1;
        for e in old_slots {
            if e.epoch == old_epoch {
                let mut idx = (e.hash as usize) & mask;
                while self.slots[idx].epoch == old_epoch {
                    idx = (idx + 1) & mask;
                }
                self.slots[idx] = e;
            }
        }
    }
}

#[inline]
fn split_sign_and_radix(s: &str) -> (bool, u32, &str) {
    let (neg, rest) = if let Some(r) = s.strip_prefix('-') {
        (true, r)
    } else if let Some(r) = s.strip_prefix('+') {
        (false, r)
    } else {
        (false, s)
    };
    if let Some(d) = rest.strip_prefix("0x").or_else(|| rest.strip_prefix("0X")) {
        (neg, 16, d)
    } else if let Some(d) = rest.strip_prefix("0o").or_else(|| rest.strip_prefix("0O")) {
        (neg, 8, d)
    } else if let Some(d) = rest.strip_prefix("0b").or_else(|| rest.strip_prefix("0B")) {
        (neg, 2, d)
    } else {
        (neg, 10, rest)
    }
}

#[inline]
fn parse_radix_mag_u64(radix: u32, digits: &str) -> Option<u64> {
    if digits.is_empty() {
        return None;
    }
    let mut acc = 0u64;
    let mut saw_digit = false;
    for b in digits.bytes() {
        if b == b'_' {
            continue;
        }
        let nib = match b {
            b'0'..=b'9' => (b - b'0') as u32,
            b'a'..=b'f' => (b - b'a' + 10) as u32,
            b'A'..=b'F' => (b - b'A' + 10) as u32,
            _ => return None,
        };
        if nib >= radix {
            return None;
        }
        saw_digit = true;
        acc = acc.checked_mul(radix as u64)?.checked_add(nib as u64)?;
    }
    saw_digit.then_some(acc)
}

#[inline]
fn parse_radix_or_sep_u64(s: &str) -> Option<u64> {
    let (neg, radix, digits) = split_sign_and_radix(s);
    if neg {
        return None;
    }
    parse_radix_mag_u64(radix, digits)
}

#[inline]
fn parse_radix_or_sep_i64(s: &str) -> Option<i64> {
    let (neg, radix, digits) = split_sign_and_radix(s);
    let mag = parse_radix_mag_u64(radix, digits)?;
    if neg {
        if mag == (i64::MAX as u64) + 1 {
            Some(i64::MIN)
        } else if mag <= i64::MAX as u64 {
            Some(-(mag as i64))
        } else {
            None
        }
    } else if mag <= i64::MAX as u64 {
        Some(mag as i64)
    } else {
        None
    }
}

#[inline]
fn parse_extended_f64(s: &str, kind: NodeKind) -> Option<f64> {
    if kind == NodeKind::Int {
        let (neg, radix, digits) = split_sign_and_radix(s);
        if digits.is_empty() {
            return None;
        }
        let mut acc = 0.0f64;
        let mut saw_digit = false;
        for b in digits.bytes() {
            if b == b'_' {
                continue;
            }
            let nib = match b {
                b'0'..=b'9' => (b - b'0') as u32,
                b'a'..=b'f' => (b - b'a' + 10) as u32,
                b'A'..=b'F' => (b - b'A' + 10) as u32,
                _ => return None,
            };
            if nib >= radix {
                return None;
            }
            saw_digit = true;
            acc = acc * (radix as f64) + (nib as f64);
        }
        return saw_digit.then_some(if neg { -acc } else { acc });
    }
    let (neg, rest) = if let Some(r) = s.strip_prefix('-') {
        (true, r)
    } else if let Some(r) = s.strip_prefix('+') {
        (false, r)
    } else {
        (false, s)
    };
    if rest.eq_ignore_ascii_case(".inf") {
        return Some(if neg {
            f64::NEG_INFINITY
        } else {
            f64::INFINITY
        });
    }
    if s.eq_ignore_ascii_case(".nan") {
        return Some(f64::NAN);
    }
    if s.contains('_') {
        let cleaned: String = s.chars().filter(|&c| c != '_').collect();
        return cleaned.parse::<f64>().ok();
    }
    None
}

#[inline(always)]
pub(crate) fn pack_first8(bytes: &[u8]) -> u64 {
    let n = bytes.len().min(8);
    let mut buf = [0u8; 8];
    buf[..n].copy_from_slice(&bytes[..n]);
    u64::from_le_bytes(buf)
}

#[inline(always)]
pub(crate) fn hash_key_bytes(key: &[u8]) -> u64 {
    mix_key_hash(pack_first8(key), key)
}

#[inline(always)]
fn mix_key_hash(first8: u64, key: &[u8]) -> u64 {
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
