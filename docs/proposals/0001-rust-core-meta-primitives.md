# Proposal 0001: Concrete Rust API of the 9 Core Primitives (`rust/flexser`)

- **Status:** `Proposed` (v3 — complete concrete Rust type, trait, and function signatures; zero prose hand-waving)
- **Target Scope:** `rust/flexser/src/core/` (`13` allowlisted files, zero `*_engine.rs`, `<= 2,600` production SLOC)

## 1. Exact Rust Primitives in `core/`

`formats/` may ONLY interact with `core/` through the 9 concrete primitives below. `fearless_simd`, `RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, `hash_key_bytes`, and `TapeNode` bitfields are strictly `pub(crate)`-private to `core/`.

### Primitive 1 — `ByteSet` & `TriviaRule` (`core/bitmask.rs`, 16/16 consumers)
Compile-time 256-bit character class that precomputes 16-byte SIMD nibble-LUT vectors inside `core/`:
```rust
#[derive(Clone, Copy)]
pub struct ByteSet { /* 256-bit mask + precomputed SIMD nibble LUTs */ }

impl ByteSet {
    pub const EMPTY: Self;
    pub const WS_INLINE: Self; // b' ', b'\t'
    pub const WS_ASCII: Self;  // b' ', b'\t', b'\r', b'\n'
    pub const fn from_bytes(bytes: &[u8]) -> Self;
    pub const fn range(lo: u8, hi: u8) -> Self;
    pub const fn union(self, other: Self) -> Self;
    pub const fn without(self, bytes: &[u8]) -> Self;
    pub const fn contains(self, b: u8) -> bool;
}

#[derive(Clone, Copy)]
pub struct TriviaRule {
    pub ws: ByteSet,
    pub line_comments: &'static [&'static [u8]],             // e.g. &[b"#"], &[b"//"], &[b"#", b";"]
    pub block_comment: Option<(&'static [u8], &'static [u8])>, // e.g. Some((b"/*", b"*/"))
    pub unicode_ws: bool,                                    // JSON5
}
```

### Primitive 2 — `SpanToken` (`core/tape.rs`, 16/16 consumers)
Opaque 64-bit slice handle (`bit 63 = in_arena`, `bits 32..63 = len`, `bits 0..32 = offset`). `formats/` cannot construct or bit-shift `SpanToken`—only `ScanCursor` and `core::lex` mint tokens (enforcing UTF-8 validity once at mint time) and write unescaped bytes directly into `ValueSink`'s backing arena/scratch (eliminating any `LexScratch -> Document.arena` double copy and removing scratch arguments from `formats/`):
```rust
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SpanToken(u64);

impl SpanToken {
    pub const EMPTY: Self;
    pub const fn len(self) -> usize;
    pub const fn is_empty(self) -> bool;
}
```

### Primitive 3 — `ScanCursor<'a>` (`core/cursor.rs`, 16/16 consumers)
Sole input cursor exposed to `formats/` (64B SIMD `tzcnt` bitmask jumps + endian readers; zero byte loops in `formats/`):
```rust
#[derive(Clone, Copy, Debug)]
pub struct LineIndent {
    pub cols: u32,
    pub has_tab: bool,
    pub is_blank_or_eof: bool,
}

impl<'a> ScanCursor<'a> {
    pub fn new(input: &'a [u8], strip_bom: bool) -> Result<Self>;
    pub fn pos(&self) -> usize;
    pub fn is_eof(&self) -> bool;
    pub fn peek(&self) -> Option<u8>;
    pub fn peek_at(&self, ahead: usize) -> Option<u8>;
    pub fn starts_with(&self, prefix: &[u8]) -> bool;
    pub fn eat(&mut self, b: u8) -> bool;
    pub fn eat_seq(&mut self, seq: &[u8]) -> bool;
    pub fn expect(&mut self, b: u8, msg: &'static str) -> Result<()>;
    pub fn fail(&self, code: ErrorCode, msg: &'static str) -> Error;

    // 64-byte SIMD structural jumps & UTF-8-validated span extraction
    pub fn skip_set(&mut self, set: ByteSet);
    pub fn skip_trivia(&mut self, rule: &TriviaRule) -> Result<bool>; // true if crossed '\n'
    pub fn eat_newline(&mut self) -> bool;                            // '\n' or "\r\n"
    pub fn skip_to_eol(&mut self);
    pub fn measure_indent(&mut self, line_comment: Option<u8>) -> LineIndent;
    pub fn take_while(&mut self, allow: ByteSet) -> SpanToken;
    pub fn take_until(&mut self, stops: ByteSet, validate_utf8: bool) -> Result<SpanToken>;
    pub fn take_until_byte(&mut self, stop: u8, validate_utf8: bool) -> Result<SpanToken>;
    pub fn take_until_seq(&mut self, needle: &[u8], unclosed: ErrorCode, validate_utf8: bool) -> Result<SpanToken>;

    // Binary & length-prefixed wire primitives (MsgPack, Bencode, Arrow, future CBOR)
    pub fn read_u8(&mut self) -> Result<u8>;
    pub fn read_be_u16(&mut self) -> Result<u16>;
    pub fn read_be_u32(&mut self) -> Result<u32>;
    pub fn read_be_u64(&mut self) -> Result<u64>;
    pub fn read_le_u32(&mut self) -> Result<u32>;
    pub fn read_le_u64(&mut self) -> Result<u64>;
    pub fn read_bytes(&mut self, len: usize, validate_utf8: bool) -> Result<SpanToken>;
    pub fn read_ascii_usize_until(&mut self, delim: u8, forbid_leading_zero: bool) -> Result<usize>;
}
```

### Primitive 4 — `EmitBuf` & `EscapeEmitLut` (`core/emit.rs`, 16/16 consumers)
The write dual of `ScanCursor`: copies 64 unescaped bytes per SIMD step and invokes the escape table only on dirty bytes:
```rust
pub struct EscapeEmitLut { /* 256-entry const escape table */ }

impl EmitBuf {
    pub fn with_capacity(cap: usize) -> Self;
    pub fn as_bytes(&self) -> &[u8];
    pub fn into_bytes(self) -> Vec<u8>;
    pub fn into_string(self) -> String;

    pub fn push_byte(&mut self, b: u8);
    pub fn push_bytes(&mut self, s: &[u8]);
    pub fn push_indent(&mut self, spaces: usize);
    pub fn push_escaped_simd(&mut self, s: &str, lut: &EscapeEmitLut);
    pub fn push_i64(&mut self, v: i64); // Radix-100 2-digit LUT
    pub fn push_u64(&mut self, v: u64);
    pub fn push_f64(&mut self, v: f64); // Shortest round-trip float
    pub fn push_rfc3339(&mut self, ts: CivilTimestamp);
    pub fn push_be_u16(&mut self, v: u16);
    pub fn push_be_u32(&mut self, v: u32);
    pub fn push_be_u64(&mut self, v: u64);
}
```

### Primitive 5 — `QuoteRule`, `FoldRule`, `NumRule`, `CivilTimestamp` (`core/lex.rs`, `core/number.rs`)
Every field on every rule struct is exercised by `>= 2` shipped formats:
```rust
#[derive(Clone, Copy)]
pub struct QuoteRule {
    pub delim: u8,                     // b'"' or b'\''
    pub triple: bool,                  // """...""" or '''...''' (TOML, Hjson)
    pub doubled_delim_escape: bool,    // "" or '' (CSV, TOML, YAML)
    pub esc_flags: u16,                // RFC8259 | HEX_X2 | UTF16_U4 | SCALAR_U8 | LINE_CONT | NUL_0
    pub allow_raw_newlines: bool,      // CSV, TOML triple, YAML, Hjson
    pub normalize_crlf: bool,          // TOML multiline, YAML, Hjson
    pub forbid_ctrl_below_0x20: bool,  // JSON, TOML, YAML
}

#[derive(Clone, Copy)]
pub struct FoldRule {
    pub stops: ByteSet,
    pub trim_trailing_inline_ws: bool,
    pub backslash_continuation: bool,  // Properties, GitConfig, dotenv
    pub dedent_cols: u32,              // YAML block/plain, Deb822
    pub fold_single_nl_to_space: bool, // YAML '>', Deb822, XML attr norm
    pub xml_entities: bool,            // XML text & attributes
}

#[derive(Clone, Copy)]
pub struct NumRule {
    pub allow_leading_plus: bool,      // JSON5, TOML, YAML
    pub allow_radix_prefix: bool,      // 0x / 0o / 0b (JSON5, TOML, YAML)
    pub allow_underscore: bool,        // TOML, JSON5
    pub allow_edge_dot: bool,          // .5 / 5. (JSON5, YAML)
    pub allow_non_finite: bool,        // inf / nan (JSON5, TOML, YAML)
    pub forbid_leading_zero: bool,     // JSON, TOML, Bencode
}

pub enum ParsedNum { Int(i64), Uint(u64), Float(f64) }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CivilTimestamp {
    pub kind: NodeKind, // Date | Time | LocalDateTime | OffsetDateTime
    pub year: i16, pub month: u8, pub day: u8,
    pub hour: u8, pub minute: u8, pub second: u8,
    pub nanosecond: u32,
    pub offset_minutes: i16, // i16::MIN = local (no offset)
}

pub fn scan_quoted<'a, S: ValueSink<'a>>(cur: &mut ScanCursor<'a>, sink: &mut S, rule: &QuoteRule) -> Result<SpanToken>;
pub fn scan_folded<'a, S: ValueSink<'a>>(cur: &mut ScanCursor<'a>, sink: &mut S, rule: &FoldRule) -> Result<SpanToken>;
pub fn parse_number(raw: &[u8], offset: usize, rule: &NumRule) -> Result<ParsedNum>;
pub fn parse_rfc3339(raw: &[u8], offset: usize) -> Result<CivilTimestamp>;
```

### Primitive 6 — `ValueSink<'a>` & `ValueSource<'a>` (`core/sink.rs`, 16/16 consumers)
Monomorphized (`#[inline(always)]`, zero vtable) algebraic event protocol driving **4 built-in sinks** (`ValidateSink`, `TapeSink<'a>`, `ColumnarSink` zero-DOM direct Arrow SoA ingestion, and `TranscodeSink<'a, E>`):
```rust
pub trait ValueSink<'a> {
    type MapState;
    type SeqState;
    type ElemState;

    fn resolve_bytes<'s>(&'s self, input: &'a [u8], tok: SpanToken) -> &'s [u8];

    fn val_null(&mut self) -> Result<()>;
    fn val_bool(&mut self, v: bool) -> Result<()>;
    fn val_i64(&mut self, v: i64, raw: Option<SpanToken>) -> Result<()>;
    fn val_u64(&mut self, v: u64, raw: Option<SpanToken>) -> Result<()>;
    fn val_f64(&mut self, v: f64, raw: Option<SpanToken>) -> Result<()>;
    fn val_str(&mut self, tok: SpanToken) -> Result<()>;
    fn val_bytes(&mut self, tok: SpanToken) -> Result<()>;
    fn val_timestamp(&mut self, ts: CivilTimestamp, raw: Option<SpanToken>) -> Result<()>;

    fn begin_map(&mut self, len_hint: Option<usize>) -> Result<Self::MapState>;
    fn map_key(&mut self, map: &mut Self::MapState, key: SpanToken) -> Result<()>;
    fn end_map(&mut self, map: Self::MapState) -> Result<()>;

    fn begin_seq(&mut self, len_hint: Option<usize>) -> Result<Self::SeqState>;
    fn end_seq(&mut self, seq: Self::SeqState) -> Result<()>;

    fn begin_elem(&mut self, name: SpanToken) -> Result<Self::ElemState>;
    fn elem_attr(&mut self, elem: &mut Self::ElemState, key: SpanToken, val: SpanToken) -> Result<()>;
    fn elem_leaf(&mut self, kind: NodeKind, body: SpanToken) -> Result<()>; // Text, CData, Comment, PI
    fn end_elem(&mut self, elem: Self::ElemState) -> Result<()>;
}
```

### Primitive 7 — `ScopeKeySet` (`core/key_set.rs`, `>= 9` consumers)
4-slot 64-bit inline SWAR short-key (`<= 7B`) fingerprint deduplicator spilling lazily into generation-stamped open-addressing hash slots (`ChildSlot` and `hash_key_bytes` remain completely hidden):
```rust
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum DupPolicy { Allow, Reject, Overwrite, PromoteToSeq }

pub enum KeyDisposition { Fresh, Duplicate(u32) }

impl ScopeKeySet {
    pub fn new() -> Self;
    pub fn clear(&mut self); // O(1) generation bump across sibling scopes
    pub fn insert(&mut self, key: &[u8], payload: u32, policy: DupPolicy, offset: usize) -> Result<KeyDisposition>;
}
```

### Primitive 8 — `OverlayTree<'a, Tag: Copy + Default>` (`core/overlay.rs`, `>= 4` consumers: `ini`, `gitconfig`, `toml`, `yaml`)
Policy-free ordered prefix tree resolving out-of-order path arrival into a contiguous DFS `ValueSink` stream. Format-specific rules live strictly in the caller's 1-byte `Tag` type (`TomlTableTag` in `formats/toml/`, `GitSecTag` in `formats/gitconfig.rs`):
```rust
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct OverlayId(u32);

pub enum PathStep {
    Created,
    ExistingMap,
    ExistingSeqLast(OverlayId),
    OccupiedScalar,
}

impl<'a, Tag: Copy + Default> OverlayTree<'a, Tag> {
    pub fn with_root_map(input: &'a [u8]) -> Self;
    pub fn root(&self) -> OverlayId;
    pub fn tag(&self, id: OverlayId) -> Tag;
    pub fn set_tag(&mut self, id: OverlayId, tag: Tag);

    pub fn step_map(&mut self, parent: OverlayId, key: SpanToken, init: Tag) -> (OverlayId, PathStep);
    pub fn append_seq_item(&mut self, parent: OverlayId, key: SpanToken, seq_tag: Tag, item_tag: Tag) -> Result<OverlayId>;
    pub fn bind_key(&mut self, map_id: OverlayId, key: SpanToken, policy: DupPolicy, offset: usize) -> Result<OverlayId>;
    pub fn children(&self, id: OverlayId) -> &[(SpanToken, OverlayId)];

    // Implements ValueSink<'a>: lets any streaming parser (e.g. inline `{...}`/`[...]`) write directly into `target`
    pub fn sink_at(&mut self, target: OverlayId) -> OverlayNodeSink<'_, 'a, Tag>;
    pub fn clone_subtree_bounded(&mut self, src: OverlayId, dst: OverlayId, rem_budget: &mut u32, offset: usize) -> Result<()>;
    pub fn flush_into<S: ValueSink<'a>>(&self, sink: &mut S) -> Result<()>;
}
```

### Primitive 9 — `parse_delimited_{seq,map}` & `split_kv_line` (`core/combinator.rs`, `>= 10` consumers)
Closure-composable container combinators replacing monolithic `brace_engine.rs` and `line_engine.rs`:
```rust
#[derive(Clone, Copy)]
pub struct DelimSeqRule {
    pub close: u8,
    pub sep: u8,
    pub allow_trailing_sep: bool, // false: JSON; true: JSON5, Hjson, TOML, YAML flow
    pub newline_as_sep: bool,     // true: Hjson
    pub trivia: TriviaRule,
}

#[derive(Clone, Copy)]
pub struct DelimMapRule {
    pub close: u8,
    pub kv_sep: u8,               // b':' (JSON/JSON5/Hjson/YAML) or b'=' (TOML inline table)
    pub entry_sep: u8,
    pub allow_trailing_sep: bool, // false: JSON, TOML 1.0 inline; true: JSON5, Hjson, YAML flow
    pub newline_as_sep: bool,     // true: Hjson
    pub dup_policy: DupPolicy,
    pub trivia: TriviaRule,
}

pub fn parse_delimited_seq<'a, S: ValueSink<'a>, F>(
    cur: &mut ScanCursor<'a>, sink: &mut S, rule: &DelimSeqRule, parse_elem: F,
) -> Result<()> where F: FnMut(&mut ScanCursor<'a>, &mut S) -> Result<()>;

pub fn parse_delimited_map<'a, S: ValueSink<'a>, FK, FV>(
    cur: &mut ScanCursor<'a>, sink: &mut S, keys: &mut ScopeKeySet, rule: &DelimMapRule,
    parse_key: FK, parse_val: FV,
) -> Result<()>
where
    FK: FnMut(&mut ScanCursor<'a>, &mut S) -> Result<SpanToken>,
    FV: FnMut(&mut ScanCursor<'a>, &mut S) -> Result<()>;
```

## 2. Final `policy.toml` Lock on Completion of Proposal 0001

1. **`[[directory_allowlists]]` on `rust/flexser/src/core`**: Freezes the exact 13 files (`mod.rs`, `error.rs`, `tape.rs`, `columnar.rs`, `sink.rs`, `bitmask.rs`, `cursor.rs`, `emit.rs`, `lex.rs`, `number.rs`, `key_set.rs`, `overlay.rs`, `combinator.rs` — zero `*_engine.rs`).
2. **`[[max_loc]]` `rust-core-modules-concise`**: `max_lines = 450` per `core/` file (`core/` total `<= 2,600` prod SLOC; whole crate cut from `~8,000+` down to `<= 6,800` prod SLOC).
3. **`[[boundaries]]` `rust-core-zero-format-identity`**: Forbids all 16 format names + `xpath` across `rust/flexser/src/core/**/*.rs`.
