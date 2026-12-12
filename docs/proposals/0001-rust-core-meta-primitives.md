# Proposal 0001: 4-Stratum Hourglass Basis, Universal Quotient-Tree XPath & Single-Definition `Wire` (`rust/flexser`)

- **Status:** `Accepted` (v6.1 — synthesized from 4 blind clean-room proposals and converged across a 5-agent independent architecture, `rustc` borrow-checker, SIMD cycle-budget, formal XPath, and 16-format red-team review panel: `5/5` approved, `0` P0 vetoes; legacy C++20 `cpp/` retired in PR #14 so `flexser` is a single-language Safe Rust repository)
- **Target Scope:** `rust/flexser/src/` (`core::prim` -> `core::model` -> `core::wire` -> `formats/*` + `arrow_ffi.rs`, `<= 2,600` `core/` production SLOC, zero `*_engine.rs`, zero single-format disguises)

## 1. Stratified Topology & Two-Sentence Contracts

Grounded in SICP stratified closure, Parnas acyclic `uses`, Clark/Beck narrow-waist spanning layers ($15\text{ wire formats} + 1\text{ Arrow ABI bridge} \leftrightarrow 4\text{ physical targets}$), and Ousterhout deep modules, `rust/flexser` consists of **4 Strata** (`core/` 3 strata + `formats/*` 1 stratum, with `src/arrow_ffi.rs` isolating C Data Interface `unsafe` FFI against `core::model::RecordBatch`):

1. **Stratum 1 — `core::prim` (`pub(super)` inside `core/`, 100% Domain-Blind Hardware & Arithmetic Algebra):**
   - *Hides:* `fearless_simd` runtime ISA dispatch (`OnceLock<PrimOps>` leaf-kernel function table keeping `formats/*` at `M = 1` SIMD monomorphization), `16x16` nibble-LUT decomposition, SWAR carry-addition chains, Keiser-Lemire UTF-8 tables, and Eisel-Lemire / Dragonbox / Hinnant calendar math.
   - *Contract:* Provides total, pure value functions over `&[u8]`, `ByteSet`, and `u64` bitplanes (`GF(2)^64` parity, odd-predecessor clearing, lazy multi-plane `BytePlan` bitmasks, RFC 3629 UTF-8 checks, and lossless numeric/civil-calendar/endian conversions) with **zero** grammar nouns ("quote", "comment", "whitespace") and **zero** target container layouts.
2. **Stratum 2 — `core::model` (Lossless 17-Kind Semantic Narrow Waist, Co-Located Physical Targets & Universal Quotient-Tree `xpath`):**
   - *Hides:* Each target privately owns its physical memory layout—`Document<'a>` hides 16-byte `TapeNode` bitfields and `arena: Vec<u8>`; `RecordBatch` hides Arrow-compatible SoA buffers and 64-row L1 mini-batch offset transposition; `Validator` hides 0-heap 256-level stack frames and streaming 64-bit key hashes; `PathStage` hides 1-byte opaque `tag: u8` trie folding into preorder `TapeNode`s; `'static` `TapeSlab` hides steady-state 0-alloc L1 record-stream transcoding; `xpath` hides 16-byte `val_or_end` $O(1)$ subtree-skip evaluation across all 15 DOM formats.
   - *Contract:* Exposes `dyn`-compatible `ValueSink<'a>` (zero-pointer-arithmetic `WireSpan<'a>`, zero-`parse_f64` `RawNumSpan<'a>`, 128B-coalesced `TextChunks`, 0-heap `PathStream<'a>` + `PathPolicy`) and `ValueCursor<'c>` (supporting `WalkOrder::{Source, LexBytes, ScalarsBeforeTables}` and centralized `NodeKind::Element -> Object` cross-format lowering), plus universal `Document<'a>` XPath querying over arbitrary `Element` / `Object` / `Array` trees.
3. **Stratum 3 — `core::wire` (Sealed Single-Definition Bidirectional Grammar Calculus & Safe `CursorSeam`):**
   - *Hides:* Compile-time monomorphization of a single grammar into `ReadWire<'s, 'a, S>` (disjoint `ReadScan<'a>` caching stateless raw 64B `block_base = pos & !63` masks + `&'s mut S`) and `WriteWire<'c, 'o, C>` (64B SIMD clean-run `EmitBuf` + fixed prefix backpatching), dual `(ByteSet / Prefix) <=> KindMask` jump tables, and post-call `drain_and_validate()` unescape guards.
   - *Contract:* Exposes sealed `Wire<'a>` (re-exporting `ByteSet`), orthogonal `EscapeSpec` (`LineCont` + `CustomEscape` function-pointer hook), `indented_str(BlockStrSpec)`, `terminated_seq`, closure-framed `framed_key`/`framed_bytes`, `sectioned_doc`, `element_scope`, and a narrow `CursorSeam` (`line_col`, `checkpoint`/`rewind`, bounded offset rescan) so all 15 byte-stream `ByteWireFormat`s define their true grammar **once** without fake config tables (`RecordSpec` / `TabularSpec` / `ReopenPolicy`).
4. **Stratum 4 — `formats/*` (15 `ByteWireFormat` Specifications + `formats/arrow.rs` Columnar Memory Bridge):**
   - *Hides:* Each module owns solely its external standard (RFC 8259, ECMA-51, RFC 4180, BEP-0003, MsgPack, TOML v1.0.0 5-state table matrix, YAML 1.2.2 Core Schema indentation/anchors, W3C XML 1.0 entities/DOCTYPE, Apache Arrow C ABI schema mapping).
   - *Contract:* The 15 wire formats implement `ByteWireFormat::wire` (`<= 280` SLOC single-file for 12 regular/binary formats; allowlisted `<= 380`-SLOC role modules for `toml`, `xml`, `yaml`), while `formats/arrow.rs` bridges `RecordBatch <-> Document<'a>` directly without byte-stream coupling.

## 2. Stratum 1: `core::prim` Exact Rust Signatures (`pub(super)`, Zero Grammar Nouns)

```rust
#![forbid(unsafe_code)]

pub(super) mod prim {
    /// Total Boolean algebra over GF(2)^64; hides branchless SWAR carry chains and shift-XOR networks.
    pub mod bit64 {
        #[must_use] pub fn prefix_xor64(edges: u64, carry: &mut u64) -> u64;
        #[must_use] pub fn clear_odd_preceded64(targets: u64, marks: u64, odd_carry: &mut u64) -> u64;
        #[must_use] pub const fn mask_before(bit: u32) -> u64;
        #[must_use] pub const fn mask_from(bit: u32) -> u64;
        #[derive(Clone, Copy)]
        pub struct SetBits64(pub u64); // Iterator<Item = u32> via trailing_zeros & m &= m - 1
    }

    /// Vectorized byte-set membership & searches; hides fearless_simd OnceLock<PrimOps> leaf dispatch.
    /// Disassembly gate (`cargo asm`): x86_64+avx2 must emit `vpshufb` + `vpmovmskb`;
    /// aarch64 NEON must emit `and.16b` bit-weights + 3-level `addp`/`uzp` tree reduction + single `u64` extract.
    pub mod scan {
        #[derive(Clone, Copy, PartialEq, Eq, Debug)]
        pub struct ByteSet([u64; 4]); // const EMPTY, byte, two, range, from_bytes, union, invert, contains

        #[derive(Clone, Copy)]
        pub struct Lut16 { /* priv 1..=3 direct-eq fast path + 16B low/high nibble planes */ }
        impl Lut16 { pub const fn from_set(set: ByteSet) -> Self; }

        #[derive(Clone, Copy)]
        pub struct BytePlan4 { /* priv 4-plane shared-load nibble LUT */ }
        impl BytePlan4 { pub const fn compile(sets: [ByteSet; 4]) -> Self; }

        pub struct PrimOps {
            pub masks64_4: fn(&[u8; 64], &BytePlan4, active_planes: u8) -> [u64; 4],
            pub find_in_set: fn(&[u8], &Lut16) -> usize,
            pub skip_in_set: fn(&[u8], &Lut16) -> usize,
            pub find_seq: fn(&[u8], &[u8]) -> Option<usize>,
            pub validate_utf8: fn(&[u8]) -> Result<(), usize>,
        }
        #[must_use] pub fn prim_ops() -> &'static PrimOps; // std::sync::OnceLock via fearless_simd::Level::new()
    }

    /// RFC 3629 UTF-8 streaming & codepoint codecs; hides Keiser-Lemire DFA state (8B stack footprint).
    pub mod utf8 {
        #[derive(Clone, Copy, Default)]
        pub struct Utf8Stream { /* pending: [u8; 4], len: u8, failed: bool */ }
        pub fn encode_codepoint(cp: u32, dst: &mut [u8; 4]) -> Option<&[u8]>;
        pub const fn combine_surrogates(hi: u16, lo: u16) -> Option<u32>;
        pub fn parse_hex_u16(b: &[u8; 4]) -> Option<u16>;
        pub fn parse_hex_u32(b: &[u8; 8]) -> Option<u32>;
    }

    /// Domain-blind SWAR integers, Eisel-Lemire/Dragonbox floats, Hinnant calendar math & endian slices.
    pub mod num {
        #[derive(Clone, Copy, PartialEq, Eq, Debug)]
        pub enum Radix { Bin = 2, Oct = 8, Dec = 10, Hex = 16 }
        #[derive(Clone, Copy, PartialEq, Debug)]
        pub enum ParsedNum { I64(i64), U64(u64), F64(f64) }
        pub fn parse_int(bytes: &[u8], radix: Radix, allow_underscore: bool) -> Option<ParsedNum>;
        pub fn parse_f64(bytes: &[u8], allow_underscore: bool) -> Option<f64>;
        pub fn format_i64(val: i64, buf: &mut [u8; 24]) -> &[u8];
        pub fn format_u64(val: u64, buf: &mut [u8; 24]) -> &[u8];
        pub fn format_f64(val: f64, buf: &mut [u8; 32]) -> &[u8];
        pub fn ymd_to_epoch_days(year: i16, month: u8, day: u8) -> Option<i32>;
        pub fn epoch_days_to_ymd(days: i32) -> (i16, u8, u8);
    }

    pub mod pack {
        #[derive(Clone, Copy, PartialEq, Eq, Debug)]
        pub enum Endian { Little, Big }
        pub fn read_array<const N: usize>(src: &[u8], at: usize) -> Option<[u8; N]>;
    }
}
```

## 3. Stratum 2: `core::model` (Borrow-Sound Narrow Waist, Co-Located Targets & Universal XPath)

### 3.1 Borrow-Sound, Object-Safe `ValueSink<'a>` & `ValueCursor<'c>`

```rust
pub mod model {
    use crate::core::error::Result;
    use crate::core::prim::num::ParsedNum;

    /// 17 lossless node discriminants (`0..=16` in `TapeNode::meta[0..5]`) + bitmask set (`KindMask::NONE` = read-only sugar).
    #[repr(u8)]
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub enum NodeKind {
        Null = 0, Bool = 1, Int = 2, Float = 3, String = 4, Object = 5, Array = 6,
        Element = 7, Text = 8, CData = 9, Comment = 10, PI = 11,
        Date = 12, Time = 13, LocalDateTime = 14, OffsetDateTime = 15, Bytes = 16,
    }
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub struct KindMask(pub u32);

    /// Zero-pointer-arithmetic zero-copy borrow carrying explicit `u32` byte offset into `input`.
    #[derive(Clone, Copy, Debug)]
    pub struct WireSpan<'a> { pub bytes: &'a [u8], pub offset: u32 }

    /// Lexical number classification: `DocBuilder` & `Validator` never run `parse_f64` (1-2 cycle 16B `TapeNode` store,
    /// 6-9 GB/s DOM parse, 8-12+ GB/s raw-span `memcpy` serialize); `BatchBuilder` parses per Arrow column type.
    #[repr(u8)]
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub enum NumLexKind { UIntDec = 0, SIntDec = 1, FloatDec = 2, NonDecInt = 3, SpecialFp = 4 }

    #[derive(Clone, Copy, Debug)]
    pub struct RawNumSpan<'a> { pub raw: &'a [u8], pub offset: u32, pub kind: NumLexKind }

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub enum TemporalVal {
        Date { year: i16, month: u8, day: u8 },
        Time { hour: u8, min: u8, sec: u8, nanos: u32 },
        LocalDateTime { year: i16, month: u8, day: u8, hour: u8, min: u8, sec: u8, nanos: u32 },
        OffsetDateTime {
            year: i16, month: u8, day: u8, hour: u8, min: u8, sec: u8, nanos: u32,
            offset_mins: Option<i16>, // `None` preserves RFC 3339 `-00:00` unknown local offset
        },
    }

    /// Object-safe streaming unescape chunks (implementations coalesce short pieces in a `[u8; 128]` stack buffer).
    /// `ReadWire` enforces `if !c.is_done() { c.drain_and_validate()?; }` after every sink call so skipped columns never desync `pos`.
    pub trait TextChunks {
        fn drive(&mut self, emit: &mut dyn FnMut(&[u8]) -> Result<()>) -> Result<()>;
        fn is_done(&self) -> bool;
        fn drain_and_validate(&mut self) -> Result<()>;
    }

    pub enum PathSeg<'a, 's> {
        Wire(WireSpan<'a>),
        Chunks(&'s mut dyn TextChunks),
    }

    /// 0-heap, unbounded-depth, unbounded-key-length lending path stream (eliminates `&[PathSeg]` E0596 & heap Vec).
    pub trait PathStream<'a> {
        fn next_seg(&mut self) -> Result<Option<(PathSeg<'a, '_>, bool, usize)>>;
    }

    /// Policy-free 1-byte opaque container tag transition: TOML's 5-state table matrix stays 100% in `formats/toml/`.
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub enum PathAction { EnterMap { new_tag: u8 }, AppendArrayMap { new_tag: u8 } }

    pub trait PathPolicy {
        fn step(&self, current_tag: u8, op: u8, off: usize) -> Result<PathAction>;
    }

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub enum KeyOrder { Source, LexBytes }

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    pub enum WalkOrder { Source, LexBytes, ScalarsBeforeTables }

    /// 100% `dyn`-compatible push narrow waist: `&mut dyn ValueSink<'a>` cuts cross-format transcoding from `15 x 15` to `15 + 15`.
    pub trait ValueSink<'a> {
        fn null(&mut self, off: usize) -> Result<()>;
        fn bool_val(&mut self, v: bool, off: usize) -> Result<()>;
        fn number_raw(&mut self, span: RawNumSpan<'a>) -> Result<()>;
        fn number_val(&mut self, val: ParsedNum, off: usize) -> Result<()>;
        fn str_wire(&mut self, s: WireSpan<'a>) -> Result<()>;
        fn str_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()>;
        fn bytes_wire(&mut self, b: WireSpan<'a>) -> Result<()>;
        fn temporal(&mut self, t: TemporalVal, raw: Option<WireSpan<'a>>, off: usize) -> Result<()>;

        fn begin_map(&mut self, len_hint: Option<usize>, order: KeyOrder, off: usize) -> Result<()>;
        fn key_wire(&mut self, k: WireSpan<'a>) -> Result<()>;
        fn key_chunks(&mut self, chunks: &mut dyn TextChunks, off: usize) -> Result<()>;
        fn end_map(&mut self, off: usize) -> Result<()>;

        fn begin_seq(&mut self, len_hint: Option<usize>, off: usize) -> Result<()>;
        fn end_seq(&mut self, off: usize) -> Result<()>;

        fn begin_elem(&mut self, tag: WireSpan<'a>) -> Result<()>;
        fn attr_wire(&mut self, k: WireSpan<'a>, v: WireSpan<'a>) -> Result<()>;
        fn attr_chunks(&mut self, k: WireSpan<'a>, v: &mut dyn TextChunks, off: usize) -> Result<()>;
        fn leaf_wire(&mut self, kind: NodeKind, body: WireSpan<'a>) -> Result<()>;
        fn leaf_chunks(&mut self, kind: NodeKind, body: &mut dyn TextChunks, off: usize) -> Result<()>;
        fn pi_wire(&mut self, target: WireSpan<'a>, data: WireSpan<'a>) -> Result<()>;
        fn end_elem(&mut self, off: usize) -> Result<()>;

        fn select_path(&mut self, op: u8, path: &mut dyn PathStream<'a>, policy: &dyn PathPolicy, off: usize) -> Result<()>;
    }
}
```

- **Honest Two-Tier Safe-Rust `Transcode` & Columnar Transposition:**
  1. **Record / Row / Stanza Streams (`ndjson`, `csv`, `deb822`, multi-doc `yaml`, `RecordBatch`):** Reuse an L1-resident `'static` `TapeSlab` (`slab.clear()` per record or 64-row mini-batch, minting short-lived `SlabSink<'slab, 'chunk>` / `SlabCursor<'slab, 'chunk>` to avoid `'a` invariance pinning) — `16–64 KiB` constant RSS and steady-state `0` heap allocations on 100 GiB streams, with zero impossible safe-Rust dual-recursive coroutines.
  2. **Single Deep Tree Documents (`json <-> toml <-> xml <-> msgpack <-> bencode`):** Materialize zero-copy `Document<'a>` once and serialize via `ValueCursor<'c>` (which centralizes `NodeKind::Element -> Object` projection when targeting non-XML formats so 14 non-XML `formats/*.rs` never carry `KindMask::ELEMENT` branches).
  3. **64-Row L1 Mini-Batch `BatchBuilder`:** Accumulates 64 rows of `(offset, len, flags)` in an 8 KiB L1 buffer, then fills each Arrow column in a tight homogeneous 64-element slice loop (eliminating per-cell column-type branch mispredictions, `Vec::push` bounds checks, and bitwise validity RMWs; NDJSON adds a 1-slot predicted key-slice match before hash fallback).

### 3.2 Universal 15-Format Quotient-Tree XPath (`core::model::xpath`)

Because `TapeNode` stores `Object` member keys and XML `Element` tag names in the identical `key` slot and shares `val_or_end` $O(1)$ subtree skipping + `parent`, `core::model::xpath` evaluates compiled XPath queries across **all 15 DOM-producing formats** via the **Named-Array Quotient-Tree Isomorphism** (provably 0 semantic drift on pure XML documents, including XML with leading `<!--comment-->` or `<?pi?>`):

```rust
fn is_unnamed_root(d: &Document, i: usize) -> bool {
    i == 0 && !d[0].has_key() && matches!(d[0].kind(), NodeKind::Object | NodeKind::Array)
}
fn is_carrier(d: &Document, i: usize) -> bool {
    i > 0 && d[i].kind() == NodeKind::Array && d[i].has_key()
}
fn is_principal(d: &Document, i: usize) -> bool {
    !is_unnamed_root(d, i) && !is_carrier(d, i)
        && !matches!(d[i].kind(), NodeKind::Text | NodeKind::CData | NodeKind::Comment | NodeKind::PI)
}
fn eff_key<'doc>(d: &'doc Document<'_>, i: usize) -> Option<&'doc str> {
    if d[i].has_key() { Some(d.node_at(i as u32).key()) }
    else { d[i].parent_opt().filter(|&p| is_carrier(d, p)).map(|p| d.node_at(p as u32).key()) }
}
fn logical_parent(d: &Document, i: usize) -> Option<usize> {
    d[i].parent_opt().and_then(|p| if is_carrier(d, p) { d[p].parent_opt() } else { Some(p) })
}
fn matches_test(d: &Document, i: usize, test: NameTest<'_>) -> bool {
    is_principal(d, i) && (test.is_wildcard() || eff_key(d, i) == Some(test.name()))
}
```

- **Closed-Form Axis Laws:** Every keyed `Array(key=K)` (`i > 0`) is a transparent carrier across **all** axes and tests (`child::K`, `child::*`, `descendant::*`, `parent::..`, `ancestor::`, `following-sibling::`, and `count()`), so `child::K ⊆ child::*` holds unconditionally, empty `"book": []` yields `0` logical nodes on both `/book` and `/*`, `/catalog/book[1]/following-sibling::book` matches `b2` via `eff_key`, and nested 2D/3D unnamed arrays (`{"cube": [[[1, 2]]]}`) unwrap only the outer named carrier (`is_carrier == false` on inner unnamed `Array`s, so `/cube/*[1]/*[2]` selects `2` and `..` climbs `5 -> 3 -> 2 -> 0`).
- **Attributes & Scalar Values:** On `Element`, `@k` queries XML attributes exclusively (100% W3C XPath 1.0); on `Object`, `@k` checks literal key `"@<k>"` first (JSON-LD / BadgerFish compatibility) and falls back to non-`Null` direct scalar member `"<k>"`. `Null` has string-value `""` (preventing `"foonull"` container text pollution); predicates format inline binary numbers on a `[u8; 40]` stack buffer (0 heap), and `XPathHit` returns `XPathAttr<'doc>` (`Borrowed(&'doc str)` or inline 40B stack buffer) with zero dangling lifetimes.

## 4. Stratum 3: `core::wire` (Single-Definition Bidirectional Calculus & `CursorSeam`)

```rust
pub mod wire {
    pub use crate::core::prim::scan::ByteSet;
    use crate::core::error::Result;
    use crate::core::model::{KeyOrder, KindMask, PathPolicy, ValueSink, WalkOrder, WireSpan};

    /// Stateless 64B-aligned raw mask window (`block_base = pos & !63`, never caching stateful `prefix_xor64`).
    pub struct ReadScan<'a> {
        pub input: &'a [u8],
        pub pos: usize,
        pub(crate) ops: &'static crate::core::prim::scan::PrimOps,
        pub(crate) block_base: usize,
        pub(crate) raw_masks: [u64; 4],
        pub(crate) depth: u16,
    }

    pub struct ReadWire<'s, 'a, S: ValueSink<'a> + ?Sized> {
        pub scan: ReadScan<'a>,
        pub sink: &'s mut S,
    }

    /// Orthogonal escape algebra decoupled from quotes: serves both quoted strings and unquoted escaped keys (`properties`),
    /// 4-mode backslash line continuations (`json5`, `gitconfig`, `.env`, `properties`, `yaml`, `toml """`),
    /// and domain-blind custom delimited escapes (`xml` `&...;` + §3.3.3 attribute whitespace normalization).
    #[derive(Clone, Copy)]
    pub enum LineCont {
        None,
        ExactNewline,               // `\<NL>` -> `` (`json5`, `gitconfig`, `.env` double-quote)
        StripLeadingWs(ByteSet),    // `\<NL><ws>*` -> `` (`properties` key/val, `yaml` double-quote)
        StripWsAndNewlines(ByteSet),// `\<ws>*<NL><ws|NL>*` -> `` (`toml` `"""..."""`)
    }

    #[derive(Clone, Copy)]
    pub struct CustomEscape {
        pub read_trigger: ByteSet,
        pub write_trigger: ByteSet,
        pub decode_one: fn(&[u8]) -> Result<(DecodedBytes, usize)>,
        pub encode_one: fn(u8) -> &'static [u8],
    }

    #[derive(Clone, Copy)]
    pub enum EscapeSpec {
        None,
        Doubled(u8),
        Backslash { pairs: &'static [(u8, u8)], unicode: UnicodeEscape, line_cont: LineCont },
        Custom(CustomEscape),
    }

    /// Indented / folded multi-line scalar primitive shared by `deb822`, `hjson '''`, and `yaml |` / `>`.
    #[derive(Clone, Copy)]
    pub struct BlockStrSpec {
        pub indent: IndentRule,
        pub fold: FoldMode,
        pub chomp: ChompMode,
        pub blank_sentinel: Option<&'static [u8]>, // `Some(b".")` for `deb822`
        pub skip_comment_lead: ByteSet,            // `ByteSet::byte(b'#')` for `deb822`
    }

    /// Sealed single-definition wire protocol: `(ByteSet / Prefix) <=> KindMask` compiles to an O(1) byte jump table
    /// on `ReadWire` and a `NodeKind` jump table on `WriteWire` (first matching `KindMask` = canonical emitter).
    pub trait Wire<'a>: sealed::Sealed + Sized {
        fn select(&mut self, trivia: &'static TriviaSpec) -> Select<'_, 'a, Self>;
        fn lit(&mut self, exact: &'static [u8]) -> Result<()>;
        fn alt_lit(&mut self, canonical: &'static [u8], read_alts: &'static [&'static [u8]]) -> Result<()>;
        fn ws(&mut self, set: ByteSet, canonical: &'static [u8]);
        fn line_end(&mut self, style: LineEnd) -> Result<()>;

        fn null_lit(&mut self, kw: &'static [u8]) -> Result<()>;
        fn bool_lit(&mut self, tru: &'static [u8], fls: &'static [u8]) -> Result<()>;
        fn number(&mut self, rule: &'static NumRule) -> Result<()>;
        fn temporal_or_number(&mut self, trule: &'static TemporalRule, nrule: &'static NumRule) -> Result<()>;
        fn quoted_str(&mut self, quote: &'static QuoteSpec) -> Result<()>;
        fn quoted_key(&mut self, quote: &'static QuoteSpec) -> Result<()>;
        fn auto_quoted_str(&mut self, quote: Option<&'static QuoteSpec>, esc: &'static EscapeSpec, stop: ByteSet) -> Result<()>;
        fn auto_quoted_key(&mut self, quote: Option<&'static QuoteSpec>, esc: &'static EscapeSpec, stop: ByteSet) -> Result<()>;
        fn indented_str(&mut self, spec: BlockStrSpec) -> Result<()>;

        fn framed_key(&mut self, hdr: impl FnOnce(&mut Self, &mut usize) -> Result<()>) -> Result<()>;
        fn framed_bytes(&mut self, utf8: PayloadUtf8, hdr: impl FnOnce(&mut Self, &mut usize) -> Result<()>) -> Result<()>;
        fn delimited_seq(&mut self, spec: &'static DelimSeq, item: impl FnMut(&mut Self) -> Result<()>) -> Result<()>;
        fn terminated_seq<T>(&mut self, policy: StreamTermPolicy, state: &mut T, term: impl FnMut(&mut Self, &mut T) -> Result<()>, item: impl FnMut(&mut Self, &mut T) -> Result<()>) -> Result<()>;
        fn delimited_map(&mut self, spec: &'static DelimMap, entry: impl FnMut(&mut Self) -> Result<()>) -> Result<()>;
        fn counted_seq(&mut self, hdr: impl FnOnce(&mut Self, &mut usize) -> Result<()>, item: impl FnMut(&mut Self) -> Result<()>) -> Result<()>;
        fn counted_map(&mut self, order: KeyOrder, hdr: impl FnOnce(&mut Self, &mut usize) -> Result<()>, entry: impl FnMut(&mut Self) -> Result<()>) -> Result<()>;
        fn sectioned_doc<T, P: PathPolicy>(
            &mut self, order: WalkOrder, policy: &'static P, state: &mut T,
            trivia: impl FnMut(&mut Self, &mut T),
            entry: impl FnMut(&mut Self, &mut T) -> Result<()>,
            section: impl FnMut(&mut Self, &mut SectionPath<'_, 'a>, &mut T) -> Result<()>,
        ) -> Result<()>;
        fn element_scope<T>(
            &mut self, state: &mut T,
            open_and_attrs: impl FnOnce(&mut Self, &mut ElemHeader<'_, 'a>, &mut T) -> Result<()>,
            children_and_close: impl FnOnce(&mut Self, WireSpan<'a>, &mut T) -> Result<()>,
        ) -> Result<()>;

        /// Controlled escape seam for context-sensitive lookahead (`yaml` single-line implicit key, `xml` `<!DOCTYPE [...]>`,
        /// and 0-heap bounded offset rescanning of `yaml` `*alias` with active-anchor cycle bitmask & `16x` step cap).
        fn cursor_seam(&mut self) -> Option<CursorSeam<'_, 'a>>;
    }

    /// Implemented by the 15 byte-stream wire formats; `formats/arrow.rs` bridges `RecordBatch` in memory directly.
    pub trait ByteWireFormat {
        const NAME: &'static str;
        fn wire<'a, W: Wire<'a>>(w: &mut W) -> Result<()>;
    }
}
```

## 5. Single-Definition Format Proofs (`formats/` — Zero Config-Table Smuggling)

1. **`formats/bencode.rs` (Closure-framed `<len>:` + `LexBytes` dict in one 22-line grammar; zero `AsciiTerminated` enum in `core/`):**
```rust
const DICT: DelimMap = DelimMap::terminated(b"d", b"e").order(KeyOrder::LexBytes);
const LIST: DelimSeq = DelimSeq::terminated(b"l", b"e");

fn len_colon<'a, W: Wire<'a>>(w: &mut W, len: &mut usize) -> Result<()> {
    w.ascii_usize(len, IntRule::STRICT_DEC)?;
    w.lit(b":")
}

fn value<'a, W: Wire<'a>>(w: &mut W) -> Result<()> {
    w.select(&TriviaSpec::NONE)
        .case(ByteSet::byte(b'd'), KindMask::MAP, |w| w.delimited_map(&DICT, |w| { w.framed_key(len_colon)?; value(w) }))
        .case(ByteSet::byte(b'l'), KindMask::SEQ, |w| w.delimited_seq(&LIST, value))
        .case(ByteSet::byte(b'i'), KindMask::INT, |w| { w.lit(b"i")?; w.number(&NumRule::STRICT_INT)?; w.lit(b"e") })
        .case(ByteSet::ASCII_DIGIT, KindMask::BYTES_OR_STR, |w| w.framed_bytes(PayloadUtf8::Utf8OrBytes, len_colon))
        .finish()
}
```

2. **`formats/csv.rs` (Explicit RFC 4180 header + row grammar in `formats/csv.rs`, zero `TabularSpec`/`RecordSpec` in `core/`):**
```rust
const CELL_STOP: ByteSet = ByteSet::from_bytes(b",\"\r\n");
const CSV_ESC: EscapeSpec = EscapeSpec::Doubled(b'"');
const CSV_QUOTE: QuoteSpec = QuoteSpec::new(b"\"", b"\"", CSV_ESC);
const ROW_CELLS: DelimSeq = DelimSeq::unbounded(b",");

pub fn csv_wire<'a, W: Wire<'a>>(w: &mut W) -> Result<()> {
    let mut cols = ColState::new();
    w.terminated_seq(
        StreamTermPolicy { skip_empty_separators: false, emit_trailing_on_nonempty: true },
        &mut cols,
        |w, _| w.line_end(LineEnd::CrLfOrLfEmitCrLf),
        |w, cols| cols.row_or_header(w, |w| w.auto_quoted_str(Some(&CSV_QUOTE), &CSV_ESC, CELL_STOP)),
    )
}
```

## 6. Final `policy.toml` Locks on Completion of Proposal 0001

1. **`rust-formats-zero-perf-plumbing` (Active Now):** Forbids `core::prim`, `PrimOps`, `BytePlan4`, `Lut16`, `SetBits64`, `prefix_xor64`, `clear_odd_preceded64`, `RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, and `hash_key_bytes` across `rust/flexser/src/formats/**/*.rs`.
2. **`[[directory_allowlists]]` on `core/prim`, `core/model`, and `core/wire`:** Freezes each leaf directory (`zero *_engine.rs`, `max_lines = 450` per file, total `core/` `<= 2,600` production SLOC; `core::model::xpath` serves all 15 DOM formats).
3. **`rust-core-zero-format-identity`:** Forbids all 16 format names across `rust/flexser/src/core/**/*.rs`.
