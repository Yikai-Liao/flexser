# Core Meta-Language Basis & Extension Proposals

Flexser's core thesis is mathematical, not taxonomic: **do not partition wire formats into single-format "meta-engine" silos inside `core/`.** Instead, `core/` provides a minimal, closed **4-Axis Orthogonal Basis**—(A) 64-byte SIMD structural bitmasks, `ScanCursor`, and `EmitBuf`, (B) bidirectional zero-copy lexical/scalar transducers, (C) polymorphic `ValueSink` / `ValueSource` event algebra, and (D) policy-free container topology (`ScopeKeySet`, `OverlayTree<Tag>`, delimited combinators)—so every wire grammar in `formats/` runs at multi-GB/s without exposing optimization plumbing or byte-at-a-time loops.

## Mandatory Proposal Gate

1. **Adapters first (`formats/`):** Every wire format—and any DOM query language over a format, such as XPath over XML—lives in `formats/` by composing `core/` basis primitives. Regular streaming/binary formats stay `<= 280` production SLOC in a single file (`formats/<fmt>.rs`); high-entropy context-sensitive grammars (`toml`, `xml`, `yaml`) split into allowlisted role modules (`<= 380` production SLOC per file) under `formats/<fmt>/`.
2. **Stop before touching `core/` or `policy.toml`:** Whenever a format or optimization appears to require a new `core/` file, a new `core/` public type/trait, or a new configuration field/variant on an existing `core/` primitive, **stop implementation and submit a proposal** (`docs/proposals/NNNN-<mechanism>.md`) for explicit maintainer approval first.
3. **Zero nominal disguises in `core/`:** Renaming a single-format parser or query evaluator into generic nouns (`yaml_engine` -> `indent_engine`, `xml` -> `markup_engine`, `csv` -> `tabular_engine`) is a boundary violation and is rejected on sight.

## Six Anti-Disguise Admission Laws

Every proposal in `docs/proposals/NNNN-<mechanism>.md` must pass all six laws:

1. **Live-Consumer Proof (Zero Vaporware Excuses):** Every `core/` module and public primitive must be called by **`>= 2` (and `>= 3` for `scan`/`lex`/`sink` primitives) distinct wire formats already shipped in `formats/`**. Citing unimplemented hypothetical consumers ("future StrictYAML", "future TSV", "future HTML") is an automatic rejection.
2. **Sub-Field Orthogonality (Zero Single-Format Policy Smuggling):** Every behavioral flag or state enum variant on a `core/` configuration struct must also be exercised by `>= 2` shipped formats (pure byte/delimiter masks excluded). Format-specific state transitions (e.g., TOML table-reopening epochs or YAML block-chomping/merge keys) must remain in `formats/<fmt>/` via generic caller tags (`OverlayTree<Tag>`).
3. **Read <-> Write Duality & `ValueSink` Polymorphism:** Read-only `Document`-locked primitives are forbidden. Parsing primitives must drive a generic monomorphized `S: ValueSink` (`ValidateSink`, `TapeSink`, `ColumnarSink`, `TranscodeSink`) and pair with their `ValueSource -> EmitBuf` serialization dual.
4. **17th-Format Basis Completeness Test:** Include `<= 10` lines of pseudocode showing how an unseen format (such as CBOR, HCL, or RON) composes the proposed primitive with existing `core/` axes without adding a parallel engine.
5. **Whole-Crate SLOC Conservation (`Delta <= 0`):** Extracting a primitive into `core/` must not inflate total crate production SLOC (`SLOC(core) + SLOC(formats)` must stay flat or decrease) and must pass local paired benchmarks against `origin/main` with `0` crashes and `0` unapproved regressions.
6. **Zero-Plumbing, Zero-Byte-Loop Caller Surface:** Include a `<= 15`-line `formats/` caller snippet proving zero `fearless_simd` / Highway imports, zero `RawSpan` / `in_arena` / `OverflowSpan` / hash-slot manipulation, and zero byte-by-byte payload loops.
