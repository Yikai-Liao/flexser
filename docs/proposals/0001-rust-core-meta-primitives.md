# Proposal 0001: Ousterhout Hourglass Core Basis & Single-Definition `BiFlow` (`rust/flexser`)

- **Status:** `Proposed` (v5 — audited by 3 independent *Philosophy of Software Design* subagents; eliminates all `QuoteBlock64`/`LineMask64`/`RecordSpec` cross-layer information leakage and co-locates target storage layouts)
- **Target Scope:** `rust/flexser/src/core/` (`core::prim` -> `core::{model,flow,topo}` + `core::target` -> single-definition `formats/`, `<= 2,600` production SLOC, zero `*_engine.rs`, zero format names)

## 1. Architectural Topology & Two-Sentence Interface Contracts

Instead of grouping modules by "uses SIMD/bitmasks" (which leaked grammar concepts like `QuoteBlock64` "comment-free single-quote family" down into `L0` and leaked `TapeNode` / `ColumnarTile64` across unrelated subsystems), `core/` is organized by **Single Authority & Self-Contained Operational Semantics** into **3 Vertical Layers + 1 Orthogonal Target Axis**:

1. **`core::prim` (`pub(super)` inside `core/`, 100% Domain-Blind Byte, Bitplane, UTF-8 & Scalar Algebra):**
   - *Hides:* `fearless_simd` runtime ISA dispatch, `16x16` Nibble-LUT Boolean rank decomposition, SWAR carry-addition chains, Keiser-Lemire SIMD UTF-8 tables, and Eisel-Lemire / Dragonbox float tables.
   - *Contract:* Provides total, pure mathematical functions over `&[u8]`, `ByteSet`, and `u64` bitplanes (`GF(2)^64` parity, alternating run followers, set-membership bitmasks, RFC 3629 UTF-8 checks, and lossless radix/float/endian scalar conversions) with **zero** grammar concepts ("quote", "comment", "whitespace") and **zero** target container layouts.
2. **`core::model` & `core::target` (Lossless 17-Kind Semantic Waist & Co-Located Storage Targets):**
   - *Hides:* Each target privately owns its physical memory layout—`target::doc` hides 16-byte `TapeNode` bitfields and `TapeTailWriter` (exposing safe `NodeRef` cursor to `formats/xml/xpath.rs`); `target::batch` hides `ColumnarTile64` and Arrow SoA buffers; `target::validate` hides its 0-heap 256-level stack bitmap; `target::transcode` hides its 64-slot L1-resident `TokenPipe`/`TapeSlab` decoupling recursive read/write call stacks in $O(F)$ code size (`16 + 16`, never `16 x 16`).
   - *Contract:* `ValueSink<'a>` and `ValueSource<'a>` preserve all 17 `NodeKind`s (including raw numeric spans alongside 64-bit scalars, 4 RFC 3339 temporal kinds, attributed `Elem`/`CData`/`Comment`/`PI`, and zero-loop `BorrowedBatch` column views).
3. **`core::flow` & `core::topo` (Sealed Bidirectional Grammar & Path-Topology Calculus):**
   - *Hides:* Compile-time monomorphization of a single grammar into `ReadFlow<'a, S>` (driving modal `BytePlan<N>` + `bit64` 64B windows) and `WriteFlow<'a, R>` (driving SIMD clean-run `EmitBuf` + 5-byte `HeaderPatch` length backpatching), `[u8; 256]` lead-byte / `TagMask` jump tables, arena path-trie folding, and inverse two-pass "scalars-before-subtables" / byte-sorted-key emission.
   - *Contract:* Exposes sealed `BiFlow<'a>` and `OverlayWorkspace<'a, State>` so `formats/` defines each wire grammar **once** as ordinary generic Rust functions (passing context-sensitive indentation, tag names, or `State` locks as plain arguments) without fake `RecordSpec` config structs or `if is_read` branching.

## 2. Layer 0: `core::prim` Exact Rust Signatures (Zero Grammar or Container Nouns)

```rust
#![forbid(unsafe_code)]

pub(super) mod prim {
    /// Total Boolean algebra over GF(2)^64; hides branchless SWAR carry chains and shift-XOR networks.
    pub mod bit64 {
        #[must_use] pub fn prefix_xor64(edges: u64, carry_in: bool) -> (u64, bool);
        #[must_use] pub fn odd_run_followers64(marks: u64, carry_in: bool) -> (u64, bool);
        #[must_use] pub const fn mask_before(bit_idx: u32) -> u64;
        #[must_use] pub const fn mask_from(bit_idx: u32) -> u64;
        pub struct SetBitIter64(u64); // Iterator<Item = u32> via trailing_zeros & m &= m - 1
    }

    /// Exact set-membership bitmasks and searches over `&[u8]`; hides fearless_simd Nibble-LUT decomposition.
    pub mod scan {
        #[derive(Clone, Copy, PartialEq, Eq)]
        pub struct ByteSet([u64; 4]); // const empty, from_bytes, with_range, union, intersect, complement, contains

        #[derive(Clone, Copy)]
        pub struct ByteClass { /* priv simd level + exact 1-or-2-pass nibble LUT */ }
        impl ByteClass {
            #[must_use] pub fn compile(set: ByteSet) -> Self;
            #[must_use] pub fn mask64(&self, src: &[u8]) -> u64;
            #[must_use] pub fn find_first(&self, src: &[u8]) -> Option<usize>;
            #[must_use] pub fn find_first_not(&self, src: &[u8]) -> Option<usize>;
        }

        #[derive(Clone, Copy)]
        pub struct BytePlan<const N: usize> { /* priv shared-load multi-channel LUT planes */ }
        impl<const N: usize> BytePlan<N> {
            #[must_use] pub fn compile(sets: [ByteSet; N]) -> Self;
            #[must_use] pub fn masks64(&self, src: &[u8]) -> [u64; N]; // single 64B load -> N exact u64 masks
        }

        #[must_use] pub fn find_seq(haystack: &[u8], needle: &[u8]) -> Option<usize>;
    }
}
```

```rust
    /// RFC 3629 UTF-8 batch & streaming validation; hides Keiser-Lemire SIMD LUTs.
    pub mod utf8 {
        pub struct Utf8Stream { /* priv cross-chunk 1..=3 byte tail state */ }
        pub fn validate(bytes: &[u8]) -> Result<(), usize>;
        pub fn to_str(bytes: &[u8]) -> Result<&str, usize>; // safe core::str::from_utf8 bridge
    }

    /// Pure numeric & civil-time byte codecs; hides SWAR 8-digit int, Eisel-Lemire, and Dragonbox tables.
    pub mod num {
        pub enum Radix { Bin = 2, Oct = 8, Dec = 10, Hex = 16 }
        pub enum ParsedScalar { I64(i64), U64(u64), F64(f64), BigDecimal }
        pub fn parse_int(bytes: &[u8], radix: Radix, allow_sep: Option<u8>) -> Result<ParsedScalar, ()>;
        pub fn parse_float(bytes: &[u8], allow_sep: Option<u8>) -> Result<f64, ()>;
        pub fn format_i64(val: i64, buf: &mut [u8; 24]) -> &str;
        pub fn format_u64(val: u64, buf: &mut [u8; 24]) -> &str;
        pub fn format_f64(val: f64, buf: &mut [u8; 32]) -> &str;
    }

    /// Endian fixed-width slices and bitmaps; hides chunks_exact SIMD byte-swap and popcount.
    pub mod pack {
        pub enum Endian { Little, Big }
        pub struct BitSlice<'a> { /* bytes, bit_offset, bit_len */ }
        pub fn read_array<const N: usize>(src: &[u8], at: usize) -> Option<[u8; N]>;
    }
}
```

**How `core::flow` hits 5–10+ GB/s over pure `core::prim` with ZERO `QuoteBlock64` leak:**
- JSON compiles `BytePlan<4>` (`"`, `\`, `{ } [ ] : ,`, whitespace): `[q, bs, punct, ws] = plan.masks64(chunk)` -> `odd_run_followers64(bs)` -> `prefix_xor64(q & !escaped)` -> `punct & !in_str`.
- CSV compiles `BytePlan<3>` (`"`, `,`, `\r\n`): since $1 \oplus 1 = 0$, `prefix_xor64(q)` directly masks `""` doubled quotes across 64B blocks (`delim & !in_field`).
- Modal formats with comments & multiple quotes (TOML/YAML/INI/JSON5) compile `BytePlan<5>` (`"`, `'`, `#`, punct, `\r\n`): in 90%+ blocks where `sq | hash == 0`, `core::flow` runs the full 64B algebraic fast path; when `sq | hash != 0`, it truncates at the first competing bit via `bit64::mask_before(stop)` and switches lexical state! `core::prim` stays 100% domain-blind and unconditionally sound.

## 3. Layer 1 (Sideways): `core::model` & Co-Located `core::target`

```rust
pub mod model {
    /// Lossless numeric token keeping both zero-copy raw span (-0.0 / 0.1000 / 1e400 / BigInt) and 64-bit scalar.
    pub struct NumVal<'a> { pub is_float: bool, pub raw: Option<&'a [u8]>, pub parsed: ParsedScalar }

    /// Streamed unescaped text pieces: 0-heap validation in Validator; single-copy arena write in Document/Batch.
    pub trait TextPieces<'a> {
        fn drive(&mut self, emit: impl FnMut(&str) -> Result<()>) -> Result<()>;
    }

    /// Push waist implemented by target::doc::DocBuilder, target::batch::BatchBuilder,
    /// target::validate::Validator, and target::transcode::TokenPipe.
    pub trait ValueSink<'a> {
        fn null(&mut self) -> Result<()>;
        fn bool_val(&mut self, v: bool) -> Result<()>;
        fn number(&mut self, n: NumVal<'a>) -> Result<()>;
        fn str_borrowed(&mut self, s: &'a str) -> Result<()>;
        fn str_pieces<P: TextPieces<'a>>(&mut self, p: &mut P) -> Result<()>;
        fn bytes(&mut self, b: &'a [u8]) -> Result<()>;
        fn temporal(&mut self, t: TemporalVal<'a>) -> Result<()>; // Date | Time | LocalDt | OffsetDt(-00:00)

        fn map_begin(&mut self, len_hint: Option<usize>) -> Result<()>;
        fn key_borrowed(&mut self, k: &'a str) -> Result<()>;
        fn key_pieces<P: TextPieces<'a>>(&mut self, p: &mut P) -> Result<()>;
        fn map_end(&mut self) -> Result<()>;

        fn seq_begin(&mut self, len_hint: Option<usize>) -> Result<()>;
        fn seq_end(&mut self) -> Result<()>;

        fn elem_begin(&mut self, tag: &'a str) -> Result<()>; // XML Element, YAML !tag, MsgPack Ext
        fn elem_attr(&mut self, k: &'a str, v: &'a str) -> Result<()>;
        fn elem_leaf(&mut self, kind: LeafKind, body: &'a str) -> Result<()>; // Text | CData | Comment
        fn elem_pi(&mut self, target: &'a str, data: &'a str) -> Result<()>;
        fn elem_end(&mut self) -> Result<()>;

        fn batch(&mut self, cols: BorrowedBatch<'a>) -> Result<()>; // Zero-loop Arrow <-> RecordBatch seam
    }

    /// Pull waist implemented by Document<'a>, RecordBatch, and Transcode TapeSlab (supports multi-pass & sorting).
    pub trait ValueSource<'a> {
        fn peek_pat(&self) -> Option<NodePat>;
        fn pull_scalar(&mut self) -> Result<ScalarView<'a>>;
        fn enter_seq(&mut self) -> Result<Option<usize>>;
        fn enter_map(&mut self, order: MapOrder) -> Result<Option<usize>>; // Preserve | LexByteKey
        fn step_item(&mut self) -> Result<bool>;
        fn pull_key(&mut self) -> Result<&'a [u8]>;
        fn leave(&mut self) -> Result<()>;
    }
}
```

## 4. Layer 1 (Upward): Sealed Bidirectional Grammar & Topology Calculus (`core::flow`, `core::topo`)

A format in `formats/` is defined **once** as a generic Rust function over `F: BiFlow<'a>` (monomorphized inside `core::flow` into `ReadFlow<'a, S: ValueSink<'a>>` and `WriteFlow<'a, R: ValueSource<'a>>`; `Sealed` prevents `if is_read` dual-code drift):

```rust
pub trait BiFlow<'a>: sealed::Sealed + Sized {
    // Quotient & framing operators (Read consumes alternatives/trivia; Write emits canonical form)
    fn lit(&mut self, exact: &'static [u8]) -> Result<()>;
    fn alt_lit(&mut self, canonical: &'static [u8], read_alts: &[&'static [u8]]) -> Result<()>;
    fn trivia(&mut self, rule: &Trivia, emit_ws: &'static [u8], g: impl FnOnce(&mut Self) -> Result<()>) -> Result<()>;
    fn between(&mut self, open: &'static [u8], close: &'static [u8], g: impl FnOnce(&mut Self) -> Result<()>) -> Result<()>;
    fn expect_or_emit_bound(&mut self, bound: &'a [u8]) -> Result<()>; // Dynamic match, e.g. XML </tag>

    // Bidirectional scalar & key operators (backed by core::prim BytePlan + bit64 + num)
    fn null_kw(&mut self, kw: &'static [u8]) -> Result<()>;
    fn bool_kw(&mut self, val: bool, kw: &'static [u8]) -> Result<()>;
    fn number(&mut self, rule: &NumAlgebra) -> Result<()>;
    fn temporal_rfc3339(&mut self) -> Result<()>;
    fn quoted_str(&mut self, rule: &QuoteAlgebra) -> Result<()>;
    fn quoted_key(&mut self, rule: &QuoteAlgebra) -> Result<()>;
    fn auto_quoted_str(&mut self, quote: &QuoteAlgebra, bare_stops: ByteSet) -> Result<()>;
    fn auto_quoted_key(&mut self, quote: &QuoteAlgebra, bare_stops: ByteSet) -> Result<()>;
    fn len_prefixed_bytes(&mut self, sep: u8, forbid_leading_zero: bool) -> Result<()>;
    fn len_prefixed_key(&mut self, sep: u8, forbid_leading_zero: bool) -> Result<()>;

    // Compile-time lead-byte (Read) & ValueTag (Write) O(1) branch dispatch
    fn choice(&mut self, branches: &[Branch<'a, Self>]) -> Result<()>;

    // Preorder & length-counted containers (zero RecordSpec!)
    fn seq_sep_by(&mut self, sep: &'static [u8], end: EndCond, trailing: Trailing, elem: fn(&mut Self) -> Result<()>) -> Result<()>;
    fn map_sep_by(&mut self, kv_sep: &'static [u8], entry_sep: &'static [u8], end: EndCond, trailing: Trailing, order: MapOrder, key: fn(&mut Self) -> Result<()>, val: fn(&mut Self) -> Result<()>) -> Result<()>;
    fn tagged_frame<H: FrameHeaderCodec>(&mut self, hdr: &H, body: impl FnOnce(&mut Self, FrameKind) -> Result<()>) -> Result<()>;

    // Adjoint path-overlay topology (Read folds reopened sections/dotted paths via State;
    // Write automatically emits scalars/arrays BEFORE [subtable] headers!)
    fn overlay_doc<State: ScopePolicy>(&mut self, body: impl FnOnce(&mut OverlayFlow<'_, 'a, Self, State>) -> Result<()>) -> Result<()>;
}
```

## 5. Single-Definition Format Proofs (`formats/` — Read + Write Defined Once, Zero `RecordSpec`)

1. **`formats/csv.rs` (True RFC 4180 grammar visible at top level; Read + Write + Arrow Batch in 9 lines):**
```rust
const CSV_QUOTE: QuoteAlgebra = QuoteAlgebra::doubled(b'"', true);
const CSV_STOPS: ByteSet = ByteSet::from_bytes(b",\r\n\"");

fn csv_cell<'a, F: BiFlow<'a>>(f: &mut F) -> Result<()> { f.auto_quoted_str(&CSV_QUOTE, CSV_STOPS) }
fn csv_row<'a, F: BiFlow<'a>>(f: &mut F) -> Result<()> { f.seq_sep_by(b",", EndCond::EolOrEof, Trailing::Forbid, csv_cell) }
pub fn csv_doc<'a, F: BiFlow<'a>>(f: &mut F) -> Result<()> { f.seq_sep_by(b"\r\n", EndCond::Eof, Trailing::AllowOnRead, csv_row) }
```

2. **`formats/bencode.rs` (Single 16-line grammar handles strict parse + byte-sorted dict serialization):**
```rust
pub fn bencode_val<'a, F: BiFlow<'a>>(f: &mut F) -> Result<()> {
    f.choice(&[
        Branch::on(NodePat::Int, b"i", |f| f.between(b"i", b"e", |f| f.number(&NumAlgebra::STRICT_INT))),
        Branch::on(NodePat::BytesOrStr, b"0123456789", |f| f.len_prefixed_bytes(b':', true)),
        Branch::on(NodePat::Seq, b"l", |f| f.between(b"l", b"e", |f| f.seq_sep_by(b"", EndCond::Byte(b'e'), Trailing::Forbid, bencode_val))),
        Branch::on(NodePat::Map, b"d", |f| f.between(b"d", b"e", |f| f.map_sep_by(b"", b"", EndCond::Byte(b'e'), Trailing::Forbid, MapOrder::LexByteKey, |f| f.len_prefixed_key(b':', true), bencode_val))),
    ])
}
```

## 6. Final `policy.toml` Locks on Completion of Proposal 0001

1. **`rust-formats-zero-perf-plumbing` (Active Now):** Forbids `core::prim`, `BytePlan`, `SetBitIter64`, `prefix_xor64`, `odd_run_followers64`, `RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, and `hash_key_bytes` across `rust/flexser/src/formats/**/*.rs`.
2. **`[[directory_allowlists]]` on `core/prim`, `core/model`, `core/target`, and `core/flow`:** Freezes each leaf directory (`zero *_engine.rs`, `max_lines = 450` per file, total `core/` `<= 2,600` prod SLOC).
3. **`rust-core-zero-format-identity`:** Forbids all 16 format names + `xpath` across `rust/flexser/src/core/**/*.rs`.
