# Core Meta-Language Extension Proposals

Flexser's core thesis is that a small, orthogonal set of **format-agnostic meta-language primitives** in `core/` delivers multi-GB/s throughput to **thin, declarative format adapters** in `formats/` (`<= 260` production SLOC) without exposing SIMD, SWAR, span-lifetime, or hash-table optimization plumbing to the adapter layer.

## Mandatory Proposal Gate

1. **Adapters first (`formats/`):** A new wire format must be implemented strictly in `formats/` by instantiating or composing existing `core/` meta-language specifications (`Spec` structs and pure token predicates).
2. **Stop before extending `core/`:** Whenever a target format cannot be expressed within `<= 260` SLOC in `formats/` without adding a `core/` module, widening a `core/` `Spec`, or adding a new `core/` primitive, **stop implementation and submit a proposal** (`docs/proposals/NNNN-<mechanism>.md`) for explicit maintainer approval before modifying `core/` or `policy.toml`.
3. **Zero format smuggling in `core/`:** Moving format-specific parsers, keyword tables, directives, or serializers into `core/` (such as `yaml_engine` or `toml_engine`) to keep `formats/*.rs` or `formats/*.hpp` artificially short is strictly forbidden.

## Four Admission Criteria for Any `core/` Primitive

Every proposal in `docs/proposals/NNNN-<mechanism>.md` must satisfy all four gates:

1. **Mechanism Identity (Zero Format Naming):** The module, types, states, and functions are named and specified strictly by structural or lexical mechanism (`IndentBlockEngine`, `PathStagingGraph`, `BlockScalarSpec`, `TemporalLexSpec`), never after a consumer format (`yaml`, `toml`, `json5`, `ini`, `msgpack`).
2. **Multi-Grammar Generality (`>= 2` Distinct Formats):** The primitive must serve at least two distinct wire grammars (or compose orthogonally with an existing structural engine, such as `LinePathEngine` + `BraceTreeEngine`). Renaming a single format's state machine into generic-sounding nouns without genuine multi-format reuse is rejected.
3. **Optimization-Opaque Adapter Surface:** The `formats/` adapter declares *what* the grammar is (delimiters, escape profiles, comment markers, state-transition tables, scalar/tag classifiers), never *how* it runs fast. `formats/` must never manipulate `fearless_simd` / Highway vectors, `RawSpan` / `in_arena` flags, `OverflowSpan`, open-addressing hash slots, or manual UTF-8 DFA cursors.
4. **Core SLOC & Multi-GB/s Leverage:** The proposal must record the expected Core Engine Production SLOC delta (`foundry code`) and explain how optimizing the primitive once accelerates every attached format.

## Proposal Template (`docs/proposals/NNNN-<mechanism>.md`)

- **Status:** `Proposed` | `Approved` | `Implemented` | `Rejected`
- **Mechanism & Layer:** Physical Substrate | Lexical & Scalar | Staging & Bounded DAG | Structural Meta-Engine
- **Consumer Grammars (`>= 2`):** Concrete mapping for each format consumer
- **Declarative `Spec` Surface (`formats/`):** Exact fields/hooks exposed to adapters (confirming zero optimization plumbing)
- **Hidden `core/` Invariants:** SIMD/SWAR kernels, zero-copy vs. arena promotion, key deduplication, and single-pass UTF-8 enforcement owned inside `core/`
- **Mechanical `policy.toml` Guards:** Allowlists, forbidden-pattern boundaries, and Core SLOC delta
