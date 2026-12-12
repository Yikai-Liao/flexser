# Documentation

Every fact has one owner. Other pages link to it and never restate its numbers or rules, so a change touches its owner and the code, not a chain of pages. Pick your task below.

## Start here

| Task | Read |
|---|---|
| Use `flexser` in a Rust project | [Getting started](guide/getting-started.md) |
| Check wire-format, zero-copy lifetime, UTF-8, or Arrow guarantees | [Format and engine semantics](../conformance/semantics.md) |
| Understand current `core/` modules, format facades, and invariants | [Engine reference](design/engine.md) |
| Review the ratified 4-stratum core meta-language (`Proposal 0001`) or propose an extension | [Meta-language proposals](proposals/README.md) · [Proposal 0001](proposals/0001-rust-core-meta-primitives.md) |
| Follow Safe Rust, `fearless_simd` containment, and Arrow FFI rules | [`AGENTS.md`](../AGENTS.md) |
| Measure paired commit changes or compare against `serde_json` / `quick-xml` | [Benchmark protocol](development/benchmarking.md) |
| Contribute, run validation, or prepare a commit | [Contributing](../CONTRIBUTING.md) |
| Check active milestones | [Roadmap](../ROADMAP.md) |
| Cut a crate release | [Releasing](../RELEASING.md) |

## Who owns what

| Fact | Owner | Update it when |
|---|---|---|
| Wire-format specs, UTF-8, DOM tape, zero-copy lifetime rules, and conformance runner commands | [Format and engine semantics](../conformance/semantics.md) | A public format, error, lifetime, or conformance contract changes |
| Live `core/` modules, `core/` vs `formats/` boundaries, and architectural invariants | [Engine reference](design/engine.md) | A core boundary, shared mechanism, or module layout changes |
| Mandatory proposal gate and 6-law admission criteria for `core/` primitives | [Meta-language proposals](proposals/README.md) | Adding or extending any `core/` primitive or `Spec` surface |
| Rust usage examples, Cargo setup, and format entry points | [Getting started](guide/getting-started.md) | A public Rust API or format facade changes |
| Repository workflow, Safe Rust boundaries, and verification commands | [`AGENTS.md`](../AGENTS.md) | A toolchain, safety, or contributor rule changes |
| Paired commit benchmarks, peer anchors (`serde_json`, `quick-xml`), units, and worker contract | [Benchmark protocol](development/benchmarking.md) | A benchmark command, workload, unit, or anchor changes |
| Mechanical governance rules, Core Engine SLOC scopes, and boundary checks | [`policy.toml`](../policy.toml) | A directory layout, SLOC scope, or boundary rule changes |
| Active architectural milestones | [Roadmap](../ROADMAP.md) | Work starts, lands, or is retired |
| Versioning, compatibility rules, and release tags | [Releasing](../RELEASING.md) | A release process or compatibility policy changes |
| PR validation, Conventional Commits, and DCO sign-off | [Contributing](../CONTRIBUTING.md) | Contributor workflow or acceptance criteria change |
| Automated PR review criteria | [Review rubric](../.agentic-review.md) | A review bar changes |
