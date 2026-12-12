# Proposal 0001: Orthogonal Core Meta-Language Primitives & Purification (`rust/flexser`)

- **Status:** `Proposed` (awaiting maintainer approval before touching `rust/flexser/src/core/`)
- **Author:** Architecture Remediation after PR #12 audit

## Problem Diagnosis

PRs #9–#12 violated Flexser's core design thesis by placing format-specific parsers and dialect specifications directly inside `rust/flexser/src/core/` (`core/yaml_engine.rs` at 2,862 lines, `core/toml_engine.rs` at 1,478 lines, 5 separate per-format parsers in `core/line_engine.rs`, 2 per-format parsers in `core/tlv_engine.rs`, and `JSON_SPEC`/`JSON5_SPEC`/`HJSON_SPEC`/NDJSON in `core/brace_engine.rs`), leaving `formats/*.rs` as hollow 34–69 line forwarders and duplicating `StagingTree` three times.

## Proposed 4-Layer Orthogonal `core/` Primitive Set

Every module in `rust/flexser/src/core/` must be format-agnostic and belong to one of four layers:

### Layer 1: Physical Substrate (`error.rs`, `tape.rs`, `simd_scan.rs`, `columnar.rs`)
- **Hidden from `formats/`:** 16-byte `TapeNode`, `OverflowSpan`, `RawSpan`/`in_arena` representation, `fearless_simd` + SWAR byte-class scanners, incremental single-pass Shift-Table UTF-8 validation, and SoA Arrow buffers.
- **Opaque Token Handle:** `formats/` interacts only with opaque `SpanToken` handles and `TapeSink` / `StagingGraph` builders without touching `RawSpan` or `in_arena`.

### Layer 2: Universal Lexical & Scalar Primitives (`escape.rs`, `lexical.rs`)
1. **`QuoteLexSpec` & `BlockScalarSpec`:**
   - Single, double, and triple-delimiter string scanner parameterized by escape profile (RFC 8259, hex-2 `\xXX`, UTF-16 surrogate `\uXXXX`, strict Unicode scalar `\uXXXX`/`\UXXXXXXXX`, doubled-quote `''`, line continuations, CRLF normalization, allowed control mask).
   - Column-dedented block scalar scanner (`Clip`/`Strip`/`Keep` chomping, `Literal`/`Folded` line folding) shared by Hjson `'''...'''`, YAML `|`/`>`, and future heredoc formats.
   - **Consumers:** JSON, JSON5, Hjson, TOML, YAML, INI, dotenv, Properties, GitConfig, CSV.
2. **`NumberLexSpec` & `TemporalLexSpec`:**
   - Parameterized sign/radix (`10`/`16`/`8`/`2`), digit-separator (`_`), leading/trailing dot, leading-zero policy, and non-finite token classifier/converter.
   - Leap-year-validated ISO-8601 / RFC 3339 `Date`, `Time`, `LocalDateTime`, and `OffsetDateTime` classifier.
   - **Consumers:** JSON, JSON5, Hjson, TOML, YAML, INI, Bencode.

### Layer 3: Reopened-Path Staging & Bounded DAG (`staging.rs`)
- **`ScopeKeyGuard`:** 4-slot 64-bit inline SWAR key deduplicator (`<= 7B` keys hit zero heap) promoting automatically to `ScopedKeyTable` (`Reject`, `KeepFirst`, `OverwriteLast`, `MultiValueArray`).
- **`PathStagingGraph`:** Single open-addressing child-indexed staging graph replacing all three duplicated `StagingTree` copies:
  - **Declarative `ContainerStateMatrix`:** 6-state lifecycle transitions (`Value`, `Implicit`, `ExplicitHeader`, `ScopedPath(epoch)`, `FrozenInline`, `AppendSeq`) expressing INI reopened sections, GitConfig `[sec "sub"]`, and TOML v1.0.0 table/dotted/inline/array-of-tables rules via a declarative transition table.
  - **Anchor Registry & Bounded DAG Operations:** Cycle-checked `&anchor`/`*alias` lookup, byte-budgeted iterative `clone_subtree`, and priority-ordered `merge_children` (`<<`).
  - **Consumers:** INI, GitConfig, Deb822, TOML, YAML (and future HCL/KDL).

### Layer 4: Six Structural Meta-Engines (`core/*_engine.rs`)
1. **`brace_engine.rs` (`BraceSpec`, `RecordStreamSpec`):** Explicit-stack delimited containers (`{...}`, `[...]`, braceless root, trivia, inline flow delegation). **Consumers:** `json`, `json5`, `hjson`, `ndjson`, plus inline flow collections in `toml` and `yaml`.
2. **`line_engine.rs` (`FlatKvSpec`, `SectionPathSpec`, `StanzaKvSpec`):** Line/continuation `key <sep> val`, dotted path assignments, `[path]`/`[[path]]`/`[sec "sub"]` headers, and blank-line stanzas over `PathStagingGraph` + `BraceSpec` inline values. **Consumers:** `env`, `properties`, `ini`, `gitconfig`, `deb822`, `toml`.
3. **`indent_engine.rs` (`IndentBlockSpec`):** Column-indentation block sequences/mappings, prolog directives/document markers, `BlockScalarSpec` delegation, `BraceSpec` flow delegation, and `PathStagingGraph` anchor/alias/merge hooks. **Consumers:** `yaml` (and future indentation-structured configs / StrictYAML).
4. **`tabular_engine.rs` (`TabularSpec`):** SIMD row/cell grid scanner & writer. **Consumers:** `csv` (and TSV/PSV dialects).
5. **`markup_engine.rs` (`MarkupSpec`) + `xpath.rs`:** Tag/attribute/entity tree engine & read-only compiled XPath. **Consumers:** `xml` (and strict markup dialects).
6. **`tlv_engine.rs` (`DelimitedTlvSpec`, `BinaryTagSpec`):** Prefix-tag & length-delimited binary cursor/emitter. **Consumers:** `bencode`, `msgpack` (and future CBOR/BSON).

## Mechanical `policy.toml` Lock-In (Un-Gameable Dual Gate)

1. **`[[directory_allowlists]]` on `rust/flexser/src/core`:** Freezes the exact 14 format-agnostic module filenames; creating `yaml_engine.rs`, `toml_engine.rs`, or any unapproved `core/` file fails `foundry check`.
2. **`[[boundaries]]` `rust-core-format-agnostic`:** Forbids format names (`json5`, `hjson`, `ndjson`, `toml`, `yaml`, `ini`, `gitconfig`, `deb822`, `bencode`, `msgpack`, `csv`, `xml`) in `rust/flexser/src/core/**/*.rs`.
3. **`[[boundaries]]` `rust-formats-zero-perf-plumbing` + `[[max_loc]] <= 260`:** Keeps **all 16** `rust/flexser/src/formats/*.rs` files `<= 260` production SLOC while forbidding `fearless_simd`, `RawSpan`, `in_arena`, `OverflowSpan`, `hash_key_bytes`, `pack_first8`, and `ChildSlot` inside `formats/`.
