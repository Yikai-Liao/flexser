# Proposal 0001: 4-Axis Orthogonal Core Basis & Zero-Silo Purification (`rust/flexser`)

- **Status:** `Proposed` (v2 — redesigned from first principles after independent subagent audit rejected v1's 6-engine taxonomy)
- **Target Scope:** `rust/flexser/src/core/`, `rust/flexser/src/formats/`, `policy.toml`

## 1. Why Both `main` and Proposal 0001-v1 Failed First Principles

1. **`main @ 0e69c7c` (`13,739` raw lines in `core/`):** Stuffed entire format parsers (`yaml_engine.rs` 2,862 lines, `toml_engine.rs` 1,478 lines, 5 hardcoded parsers in `line_engine.rs`, 2 in `tlv_engine.rs`, dialect specs in `brace_engine.rs`, and DOM query evaluator `xpath.rs` 731 lines) into `core/` to game an arbitrary flat `formats/*.rs <= 260` red line.
2. **Proposal 0001-v1 (Rejected "Nominal Abstraction Fallacy"):** Renamed format buckets into 6 monolithic `*_engine.rs` silos (`indent_engine` = 1-consumer YAML disguise citing vaporware StrictYAML; `markup_engine` + `xpath` = 1-consumer XML disguise; `tabular_engine` = 1-consumer CSV disguise; `tlv_engine` = forced marriage of ASCII Bencode and binary MsgPack), leaked TOML's 6-state table-reopening automaton and YAML's merge/block-chomp rules into `core/staging.rs` and `core/lexical.rs`, and locked parsing to read-only `TapeSink` DOM materialization.

## 2. Physics of Multi-GB/s Throughput (The Ramanujan Cut)

Across all wire payloads, $85\%\text{–}95\%$ of bytes belong to **data-plane spans** (string bodies, keys, numbers, indentation runs, comments, text/CDATA, binary payloads) and only $5\%\text{–}15\%$ are **control-plane structural transitions**:

$$T_{\text{total}} = N_{\text{bytes}} \cdot C_{\text{data-plane}} + N_{\text{tokens}} \cdot C_{\text{control-plane}}$$

A grammar written cleanly in `formats/` runs at **3–12 GB/s** with zero optimization plumbing as long as:
1. `formats/` never loops byte-by-byte: every skip, indent measurement, delimiter jump, string scan, UTF-8 check, number conversion, and escaped write executes in **64-byte SIMD blocks (`tzcnt` bitmask jumps)** inside `core/`.
2. `formats/` never touches physical memory layout or lifetimes: scalars pass as opaque `SpanToken`s and structural events stream into monomorphized `#[inline(always)]` `S: ValueSink` / out of `V: ValueSource`.

## 3. The 4-Axis Orthogonal `core/` Basis (`13` Flat Files, Zero `*_engine.rs`, `<= 2,600` Prod SLOC)

### Axis A — Vectorized Data-Plane Cursor & Emitter Algebra (`bitmask.rs`, `cursor.rs`, `emit.rs`)
- **`bitmask.rs` (`>= 15` live consumers):** 64B `fearless_simd` + SWAR character-class bitmasks (`CharClassMask64`), branchless cross-block backslash-parity + prefix-XOR `unescaped_quote_mask`, and streaming SIMD Shift-Table UTF-8 state.
- **`cursor.rs` (`ScanCursor<'a>`, `16/16` live consumers):** Sole read handle exposed to `formats/`—`skip_ws`, `measure_line_indent() -> LineIndent`, `skip_until_byte`, `skip_until_seq` (SIMD 2-byte anchor jump for block comments/CDATA), `take_until_class(delim_set) -> RawLexeme` (carrying cached `has_escape` / `has_non_ascii` bits so clean spans become zero-copy `SpanToken`s with zero re-scan), plus `read_u8`, `read_be_*`, `read_le_*`, `read_bytes`, `read_ascii_uint_until`.
- **`emit.rs` (`EmitBuf`, `16/16` live consumers):** Write dual of `ScanCursor`—64B SIMD clean-span bulk writer (`write_escaped_simd(s, &EscapeEmitLut)`), radix-100 integer / float formatters, `write_indent`, and endian-typed binary writers.

### Axis B — Bidirectional Zero-Copy Lexical & Scalar Transducers (`lex.rs`, `number.rs`)
- **`lex.rs` (`>= 13` live consumers):** Opaque `SpanToken` + watermark-rewinding `LexScratch` (zero heap allocation under `ValidateSink` / `ColumnarSink` / `TranscodeSink`; single-copy arena commit under `TapeSink`); `scan_quoted` / `emit_quoted` (backslash escapes, doubled quotes `""`/`''`, delimited multiline `"""`/`'''`); `scan_folded_span` (line continuations, whitespace folding, generic `&`-entity hook).
- **`number.rs` (`>= 10` live consumers):** `parse_number` / `emit_number` (radices `10/16/8/2`, `_` separators, sign/dot/leading-zero/non-finite flags) and pure bidirectional `parse_rfc3339` / `emit_rfc3339` (`toml` + `arrow` `Timestamp` columns).

### Axis C — Polymorphic Event Algebra & Physical Substrates (`sink.rs`, `tape.rs`, `columnar.rs`, `error.rs`)
- **`sink.rs` (`16/16` live consumers):** Monomorphized `ValueSink` and `ValueSource` traits plus zero-allocation `ValidateSink` and zero-DOM streaming `TranscodeSink<E: FormatEmitter>`.
- **`tape.rs` (`15/16` live consumers):** 16-byte `TapeNode` DOM `Document<'a>`, `TapeSink<'a>`, and `TapeSource<'a>` (`RawSpan`, `OverflowSpan`, and `in_arena` bitfields stay `pub(crate)`-private to `core/`).
- **`columnar.rs` (`>= 5` live consumers: `arrow`, `csv`, `ndjson`, `json`, `msgpack`, `deb822`):** Pure-Rust typed SoA `RecordBatch` implementing `ColumnarSink` (zero-DOM direct ingestion!) and `ColumnarSource` (Arrow C Data ABI pointers live solely in `formats/arrow.rs`).

### Axis D — Policy-Free Container Topology & Micro-Combinators (`key_set.rs`, `overlay.rs`, `combinator.rs`)
- **`key_set.rs` (`ScopeKeySet`, `>= 9` live consumers):** 4-slot 64-bit inline SWAR short-key fingerprint deduplicator spilling lazily into reusable open-addressing slots (`DupPolicy { Allow, Reject, Overwrite, PromoteToSeq }`), hiding `hash_key_bytes` and `ChildSlot`.
- **`overlay.rs` (`OverlayTree<Tag: Copy + Default>`, `>= 4` live consumers: `ini`, `gitconfig`, `toml`, `yaml`):** Policy-free ordered prefix overlay tree & bounded DAG expander carrying a **1-byte caller-owned generic `Tag`** (keeping `TomlTableState` inside `formats/toml/` and `GitSectionState` inside `formats/gitconfig.rs`):
  - `navigate_map(parent, key, default_tag) -> (NodeId, &mut Tag, LookupState)` and `append_seq_map(parent, key, tag) -> NodeId`
  - `node_sink(&mut self, node: NodeId) -> OverlayNodeSink<'_, Tag>` (implements `ValueSink` so inline `{...}`/`[...]` parsers stream directly into any overlay subtree)
  - `copy_subtree_bounded(src, dst, ExpandBudget)` (ancestor cycle bit + total node budget; YAML anchor registry stays in `formats/yaml/`)
  - `flush_into<S: ValueSink>(&self, sink: &mut S)` (single-pass DFS emission into any `ValueSink`)
- **`combinator.rs` (`>= 8` live consumers):** Closure-composable `parse_delimited_map` / `parse_delimited_seq` (shared across top-level `json`/`json5`/`hjson` and inline flow `{...}`/`[...]` inside `toml` and `yaml`) plus `split_kv_line` (`env`, `properties`, `ini`, `gitconfig`, `deb822`, `toml`).

## 4. 17th-Format Completeness & Zero-Plumbing Caller Proof

- **Unseen Binary Format (CBOR RFC 8949) — Zero `core/` Edits:** Reads initial major-type/additional-info byte via `ScanCursor::read_u8` + `read_be_{u16,u32,u64}`, slices text/bytes into `SpanToken`, streams counted/indefinite maps & arrays straight into `S: ValueSink`, and serializes from `V: ValueSource` into `EmitBuf`.
- **Unseen Config Format (HCL) — Zero `core/` Edits:** Uses `ScanCursor::skip_ws` + `skip_until_seq` for comments, `scan_quoted` for strings, `OverlayTree<HclBlockTag>` for nested `resource "type" "name" { ... }` blocks, and `combinator::parse_delimited_map` via `tree.node_sink(block_id)` for attributes/expressions.
- **Opaque Caller Proof (`formats/csv.rs` -> direct Arrow `ColumnarSink` or `TapeSink`):**
```rust
pub fn parse_into<'a, S: ValueSink>(input: &'a [u8], sink: &mut S) -> Result<(), Error> {
    let mut cur = ScanCursor::new(input);
    let mut scratch = LexScratch::new();
    let mut rows = sink.begin_seq(None)?;
    while !cur.is_eof() {
        let mut row = sink.begin_seq(None)?;
        loop {
            let cell = if cur.eat_byte(b'"') {
                lex::scan_quoted(&mut cur, &mut scratch, CSV_QUOTE)?
            } else {
                cur.take_clean_token(CSV_CELL_STOPS)?
            };
            sink.str(cell, cur.lex_ctx(&scratch))?;
            if !cur.eat_byte(b',') { cur.eat_newline()?; break; }
        }
        sink.end_seq(row)?;
    }
    sink.end_seq(rows)
}
```

## 5. Two-Tier Format Layout & Final `policy.toml` Locks

- **Tier 1 (`13` single-file regular/binary formats `formats/*.rs <= 280` prod SLOC):** `json`, `json5`, `hjson`, `ndjson`, `env`, `properties`, `ini`, `gitconfig`, `deb822`, `csv`, `bencode`, `msgpack`, `arrow` (active in `policy.toml` now).
- **Tier 2 (`3` allowlisted role subdirectories `formats/{toml,xml,yaml}/*.rs <= 380` prod SLOC/file):** `toml/{mod,parse,emit}.rs`, `xml/{mod,parse,emit,xpath}.rs` (moving `xpath.rs` out of `core/`), and `yaml/{mod,block,scalar,emit}.rs` (active in `policy.toml` now).
- **Final `core/` Purification Lock (activated on completion of the Proposal 0001 PR stack):**
  1. `[[directory_allowlists]]` on `rust/flexser/src/core` freezing the exact 13 files (`mod.rs`, `error.rs`, `tape.rs`, `columnar.rs`, `sink.rs`, `bitmask.rs`, `cursor.rs`, `emit.rs`, `lex.rs`, `number.rs`, `key_set.rs`, `overlay.rs`, `combinator.rs` — zero `*_engine.rs`).
  2. `[[max_loc]]` `rust-core-modules-concise` (`max_lines = 450` per `core/` file) + whole-crate SLOC reduction from `~8,000+` prod SLOC down to `<= 6,800` prod SLOC (`core/` `<= 2,600`).
  3. `[[boundaries]]` `rust-core-zero-format-identity` forbidding all 16 format names + `xpath` across `rust/flexser/src/core/**/*.rs`.
