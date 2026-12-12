# Proposal 0001: Two-Layer (`L0` + `L1`) Core Basis (`rust/flexser`)

- **Status:** `Proposed` (v4 — strictly two-layer `L0` physical micro-kernels + `L1` 6-primitive algebraic surface after SIMD Microarchitecture & IR Censor vetoed flat 1-layer v3)
- **Target Scope:** `rust/flexser/src/core/` (`core/l0/` internal + `core/` `L1` surface, `<= 2,600` production SLOC, zero `*_engine.rs`, zero format names)

## 1. Why a Single Flat Layer Fails (The Safe-Rust SIMD Impossibility Triangle)

Under `#[forbid(unsafe_code)]` + `fearless_simd = "1.3"` + zero-plumbing `formats/`, any **1-layer** primitive surface hits three fatal deadlocks (collapsing v3 to `0.19–0.95 GB/s`):

1. **LLVM `TTI.areInlineCompatible` Wall & x86 `vzeroupper` Storm:** `fearless_simd` runs inside `#[target_feature(enable = "neon" / "avx2")]`. LLVM forbids inlining a `+avx2`/`+neon` callee *up* into a baseline `formats/` loop (`CalleeFeatures !<= CallerFeatures`), burning `14–22 cyc/token` on ABI calls + `vzeroupper`—whereas LLVM *does* inline a baseline `formats/` closure *down* into a `+avx2`/`+neon` caller (`Baseline <= CallerFeatures`).
2. **32x Overlapping SIMD Reload on Short Tokens (`1,2,3,4\n` or `{"a":1,"b":2}`):** Per-token `take_until` reloads `[pos..pos+64]` on every 2-byte token instead of filling a resident `256B (4 x 64B)` bitplane window once and draining tokens in scalar registers via `u64::trailing_zeros()`.
3. **6 Remaining Single-Format Leaks in v3:** `ValueSink::{ElemState, begin_elem, ...}` (XML-only), `OverlayTree::clone_subtree_bounded` (YAML-only), `TriviaRule::unicode_ws` (JSON5-only), and 7 endian/length helpers on `ScanCursor` (`read_le_*`, `read_be_*`, `read_ascii_usize_until`).

## 2. Layer 0 (`src/core/l0/`, `pub(crate)`-Private to `core/`, Zero Visibility in `formats/`)

`L0` encapsulates all hardware vector types, `#[target_feature]` regions, bitplanes, and batch slice reservations in 5 micro-kernels (`policy.toml` mechanically forbids `core::l0` in `formats/**`):

```rust
pub(crate) mod l0 {
    /// 1. Inverted whole-document #[target_feature] dispatcher:
    /// Enters +neon / +avx2 / +avx512 ONCE so baseline formats/ closures inline DOWN into SIMD loops.
    pub(crate) struct SimdEntry { /* fearless_simd::Level */ }
    impl SimdEntry {
        pub(crate) fn detect() -> Self;
        pub(crate) fn run<R>(self, f: impl FnOnce(/* S: Simd */) -> R) -> R;
    }

    /// 2. Resident 256-byte (4 x 64B cache-line) pre-classified bitplane window:
    /// Fills 4 x u64 bitmasks per 256B (~0.06 cyc/B) + branchless prefix_xor64 (isomorphic for both
    /// `\"` backslash escapes and CSV `""` doubled quotes!) + streaming UTF-8 DFA (1-cyc ASCII shortcut).
    pub(crate) struct BlockMask256 {
        pub(crate) base_offset: u32,
        pub(crate) valid_bytes: u16,
        pub(crate) carry_quote: u64,
        pub(crate) carry_odd_esc: u64,
        pub(crate) utf8_state: u8,
        pub(crate) ws_mask: [u64; 4],
        pub(crate) in_quote_mask: [u64; 4],
        pub(crate) quote_edge_mask: [u64; 4],
        pub(crate) esc_trigger_mask: [u64; 4],
    }

    /// 3. Zero-copy borrowed vs. single-copy dirty arena allocator minting SpanToken(u64).
    pub(crate) struct LexArena { /* Document arena or watermark-rewinding stack buffer */ }

    /// 4. Safe-Rust 64-slot pre-reserved `&mut [TapeNode; 64]` writer eliminating Vec::push branches.
    pub(crate) struct TapeBatchWriter { /* Vec<TapeNode> + 64-slot window cursor + open_stack */ }

    /// 5. L1-resident `64 rows x K cols` SpanToken tile transposing row-major input into SoA Arrow columns.
    pub(crate) struct ColumnarTile64 { /* 64 * K reusable tile */ }
}
```

## 3. Layer 1 (`src/core/`, Sole Surface Exposed to `formats/` — 6 Orthogonal Primitives)

### L1 Primitive 1 — Declarative Lexical Specs (`CharClass`, `TriviaSpec`, `QuoteSpec`, `FoldSpec`, `NumSpec`)
```rust
#[derive(Clone, Copy)]
pub struct CharClass { /* const 256-bit bitmap + precomputed 16B SIMD lo/hi nibble LUTs */ }

pub struct TriviaSpec {
    pub ws: CharClass,
    pub line_comments: &'static [&'static [u8]],
    pub block_comment: Option<(&'static [u8], &'static [u8])>, // zero single-consumer unicode_ws
}

pub enum QuoteEscape {
    None,
    DoubledQuote,                                                     // CSV "", TOML '', YAML ''
    Backslash(&'static EscapeLut),                                    // JSON, JSON5, TOML, YAML, INI, Env, Properties, GitConfig
    Custom { trigger: u8, decode: fn(&[u8], &mut Vec<u8>) -> Result<()> }, // 98% clean 10 GB/s SIMD fast path; dirty callback in formats/
}

pub struct QuoteSpec {
    pub quote: u8,
    pub triple: bool,
    pub allow_multiline: bool,
    pub escape: QuoteEscape,
}

pub struct FoldSpec {
    pub stops: CharClass,
    pub trim_inline_ws: bool,
    pub backslash_continuation: bool,
    pub dedent_cols: u32,
    pub fold_single_nl_to_space: bool,
}

pub struct NumSpec {
    pub allow_leading_plus: bool,
    pub allow_radix_prefix: bool,
    pub allow_underscore: bool,
    pub allow_edge_dot: bool,
    pub allow_non_finite: bool,
    pub forbid_leading_zero: bool,
}
```

### L1 Primitive 2 — Windowed Readers (`TextScanner<'a>` & `BinReader<'a>`)
`TextScanner` carries `L0::BlockMask256` internally (refilling once per 256B with integrated streaming UTF-8 validation; all jumps inside the 256B window are 1–2 cycle inline `tzcnt` bit ops with zero `validate_utf8: bool` flags). `BinReader` collapses 7 endian methods into `read_array<const N: usize>()`:
```rust
pub struct LineIndent { pub spaces: u32, pub tabs: u32, pub next: Option<u8> }

pub struct TextScanner<'a> { /* &'a [u8] + l0::BlockMask256 + &mut l0::LexArena */ }
impl<'a> TextScanner<'a> {
    pub fn is_eof(&self) -> bool;
    pub fn offset(&self) -> usize;
    pub fn peek(&self) -> Option<u8>;
    pub fn eat(&mut self, b: u8) -> bool;
    pub fn eat_seq(&mut self, seq: &[u8]) -> bool;
    pub fn skip_ws(&mut self);
    pub fn skip_trivia(&mut self, spec: &TriviaSpec) -> Result<bool>;
    pub fn line_indent(&mut self) -> LineIndent;
    pub fn span_while(&mut self, cls: CharClass) -> SpanToken;
    pub fn span_until(&mut self, stop: CharClass) -> SpanToken;
    pub fn scan_quoted(&mut self, spec: &QuoteSpec) -> Result<SpanToken>;
    pub fn scan_escaped(&mut self, stop: CharClass, esc: QuoteEscape) -> Result<SpanToken>;
    pub fn scan_folded(&mut self, spec: &FoldSpec) -> Result<SpanToken>;
    pub fn parse_num(&mut self, spec: &NumSpec) -> Result<Scalar>;
    pub fn parse_civil_time(&mut self) -> Result<CivilTime>;
}

pub struct BinReader<'a> { /* &'a [u8] + offset */ }
impl<'a> BinReader<'a> {
    pub fn is_eof(&self) -> bool;
    pub fn peek(&self) -> Option<u8>;
    pub fn eat(&mut self, b: u8) -> bool;
    pub fn read_u8(&mut self) -> Result<u8>;
    pub fn read_array<const N: usize>(&mut self) -> Result<[u8; N]>;
    pub fn read_slice(&mut self, len: usize) -> Result<&'a [u8]>;
    pub fn read_str(&mut self, len: usize) -> Result<SpanToken>; // runs L0 SIMD UTF-8 check
}
```

### L1 Primitive 3 — SIMD Batch Writer (`EmitBuf<'a>`)
Runs inside `L0::SimdEntry` (64B clean-run SIMD block copy + radix-100/float formatters):
```rust
impl<'a> EmitBuf<'a> {
    pub fn push_u8(&mut self, b: u8);
    pub fn push_bytes(&mut self, bytes: &[u8]);
    pub fn push_array<const N: usize>(&mut self, arr: [u8; N]);
    pub fn push_indent(&mut self, depth: usize, unit: &[u8]);
    pub fn push_quoted(&mut self, s: &str, spec: &QuoteSpec);
    pub fn push_scalar(&mut self, val: Scalar, num_spec: &NumSpec);
}
```

### L1 Primitive 4 — 7-Method Algebraic `ValueSink<'a>` & `ValueSource<'a>` (Zero XML `ElemState`)
Eliminates 18-method bloat and XML-only `ElemState`: `tag(SpanToken)` serves XML element names, YAML `!tag`, and MsgPack `Ext`; `key(SpanToken)` inside ordered `begin_seq` serves XML `@attr` (preserving exact mixed-content order for XPath via `NodeFlag::KEYED`), YAML `!!omap`, `gitconfig`/`deb822` multi-key sections, and Arrow `StructArray` fields:
```rust
#[derive(Clone, Copy)]
pub struct SpanToken(u64);

#[derive(Clone, Copy)]
pub enum Scalar {
    Null, Bool(bool), I64(i64), U64(u64), F64(f64),
    Str(SpanToken), Bytes(SpanToken), Time(CivilTime),
}

pub trait ValueSink<'a> {
    type Scope;
    fn resolve(&self, span: SpanToken) -> &'a [u8];
    fn val(&mut self, v: Scalar) -> Result<()>;
    fn val_str_row(&mut self, cells: &[SpanToken]) -> Result<()>; // L0 TapeBatchWriter / ColumnarTile64 fast lane
    fn tag(&mut self, name: SpanToken) -> Result<()>;
    fn key(&mut self, name: SpanToken) -> Result<()>;
    fn begin_map(&mut self, len_hint: Option<usize>) -> Result<Self::Scope>;
    fn begin_seq(&mut self, len_hint: Option<usize>) -> Result<Self::Scope>;
    fn end(&mut self, scope: Self::Scope) -> Result<()>;
}
```

### L1 Primitive 5 — `L0`-Fused Structural & Record Combinators
Each combinator enters `L0::SimdEntry::run` **once** for the whole document/scope so `formats/` baseline closures inline *down* into the `+neon`/`+avx2` vector kernel (`0` `vzeroupper`, `0` overlapping reloads):
```rust
pub struct RecordSpec {
    pub field_sep: u8,
    pub quote: Option<QuoteSpec>,
    pub comment_prefix: Option<u8>,
    pub trim_ws: bool,
}

pub fn scan_records<'a, S: ValueSink<'a>>(
    sc: &mut TextScanner<'a>, spec: &RecordSpec,
    on_record: impl FnMut(&[SpanToken], &mut S) -> Result<()>, sink: &mut S,
) -> Result<()>; // CSV, NDJSON, line-KV record streams

pub fn parse_delimited_seq<'a, S: ValueSink<'a>>(
    sc: &mut TextScanner<'a>, sink: &mut S, rule: &DelimSeqRule,
    parse_elem: impl FnMut(&mut TextScanner<'a>, &mut S) -> Result<()>,
) -> Result<()>; // JSON, JSON5, Hjson, TOML arrays, YAML flow seq

pub fn parse_delimited_map<'a, S: ValueSink<'a>>(
    sc: &mut TextScanner<'a>, sink: &mut S, keys: &mut ScopeKeySet, rule: &DelimMapRule,
    parse_key: impl FnMut(&mut TextScanner<'a>, &mut S) -> Result<SpanToken>,
    parse_val: impl FnMut(&mut TextScanner<'a>, &mut S) -> Result<()>,
) -> Result<()>; // JSON, JSON5, Hjson, TOML inline table, YAML flow map

pub fn split_kv_line<'a>(
    sc: &mut TextScanner<'a>, seps: CharClass,
) -> Result<Option<(SpanToken, SpanToken)>>; // INI, Env, Properties, GitConfig, Deb822
```

### L1 Primitive 6 — Policy-Free Scope & Prefix Topology (`ScopeKeySet`, `OverlayTree<'a, Tag>`)
Removes YAML-only `clone_subtree_bounded`; unifies full flush and bounded subtree replay into a single read-only `emit_node(id, sink, &mut budget)` (`flush` = `emit_node(NodeId::ROOT, sink, &mut usize::MAX)`):
```rust
pub struct ScopeKeySet { /* 4-slot 64-bit SWAR inline fingerprint + lazy hash spill */ }

pub struct OverlayTree<'a, Tag: Copy + Default> { /* INI, GitConfig, Properties, Deb822, TOML, YAML */ }
impl<'a, Tag: Copy + Default> OverlayTree<'a, Tag> {
    pub fn tag(&self, id: NodeId) -> Tag;
    pub fn set_tag(&mut self, id: NodeId, tag: Tag);
    pub fn step_map(&mut self, parent: NodeId, key: SpanToken) -> Result<NodeId>;
    pub fn append_seq_item(&mut self, parent: NodeId, key: SpanToken) -> Result<NodeId>;
    pub fn bind_scalar(&mut self, map: NodeId, key: SpanToken, val: Scalar, policy: DupPolicy) -> Result<NodeId>;
    pub fn sink_at(&mut self, id: NodeId) -> OverlayNodeSink<'_, 'a, Tag>; // impl ValueSink<'a>
    pub fn emit_node<S: ValueSink<'a>>(&self, id: NodeId, sink: &mut S, budget: &mut usize) -> Result<()>;
}
```

## 4. `formats/` Proof: 14-Line `csv.rs` Running at 3–9+ GB/s (Zero Byte Loops, Zero Quote Branches)

```rust
const CSV_SPEC: RecordSpec = RecordSpec {
    field_sep: b',',
    quote: Some(QuoteSpec {
        quote: b'"', triple: false, allow_multiline: true, escape: QuoteEscape::DoubledQuote,
    }),
    comment_prefix: None,
    trim_ws: false,
};

pub fn parse_into<'a, S: ValueSink<'a>>(sc: &mut TextScanner<'a>, sink: &mut S) -> Result<()> {
    let doc = sink.begin_seq(None)?;
    scan_records(sc, &CSV_SPEC, |cells, sink| sink.val_str_row(cells), sink)?;
    sink.end(doc)
}
```

## 5. Final `policy.toml` Locks on Completion of Proposal 0001

1. **`rust-formats-zero-perf-plumbing` (Active Now):** Forbids `core::l0`, `SimdEntry`, `BlockMask256`, `TapeBatchWriter`, `ColumnarTile64`, `RawSpan`, `OverflowSpan`, `in_arena`, `ChildSlot`, and `hash_key_bytes` in `rust/flexser/src/formats/**/*.rs`.
2. **`[[directory_allowlists]]` on leaf directories `rust/flexser/src/core/l0` and `rust/flexser/src/core/l1` (with `core/mod.rs` keeping `pub(crate) mod l0;` private and re-exporting `pub use l1::*;`):** Freezes `L0` (`mod.rs`, `simd_entry.rs`, `bitmask256.rs`, `arena.rs`, `batch_tape.rs`, `tile64.rs`) and `L1` (`mod.rs`, `error.rs`, `spec.rs`, `scanner.rs`, `emit.rs`, `sink.rs`, `tape.rs`, `columnar.rs`, `combinator.rs`, `topo.rs` — zero `*_engine.rs`).
3. **`rust-core-zero-format-identity` + `max_lines = 450` per `core/` file:** Zero format names + zero `xpath` in `core/`; `core/` `<= 2,600` prod SLOC.
