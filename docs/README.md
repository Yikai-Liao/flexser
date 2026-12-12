# Documentation

Every fact has one owner. Other pages link to it and never restate its numbers or rules, so a change touches its owner and the code, not a chain of pages. Pick your task below.

## Start here

| Task | Read |
|---|---|
| Use the library in C++20 | [Getting started](guide/getting-started.md) |
| Check wire-format, lifetime, UTF-8, or Arrow guarantees | [Shared semantics](../conformance/semantics.md) |
| Understand or modify the core engine or a format binding | [Engine reference](design/engine.md) |
| Propose a new or extended `core/` meta-language primitive | [Meta-language proposals](proposals/README.md) |
| Follow C++20 compiler, SIMD containment, and sanitizer rules | [C++ implementation guide](../cpp/AGENTS.md) |
| Measure changes or compare against `yyjson` / `pugixml` | [Benchmark protocol](development/benchmarking.md) |
| Contribute, run validation, or prepare a commit | [Contributing](../CONTRIBUTING.md) |
| Plan future work (including the Rust implementation) | [Roadmap](../ROADMAP.md) |
| Cut a language package release | [Versions and releases](../RELEASING.md) |

## Who owns what

| Fact | Owner | Update it when |
|---|---|---|
| Wire-format specs, UTF-8, DOM tape, zero-copy lifetime rules, and conformance runner commands | [Shared semantics](../conformance/semantics.md) | A public format, error, lifetime, or conformance contract changes |
| Core structural engines, cross-engine mechanisms, `core/` vs `formats/` boundaries, and architectural invariants | [Engine reference](design/engine.md) | A core engine boundary, shared primitive, or invariant changes |
| Mandatory proposal gate and admission criteria for `core/` meta-language extensions | [Meta-language proposals](proposals/README.md) | Adding or extending any `core/` primitive or `Spec` surface |
| C++20 usage examples, CMake FetchContent integration, and format entry points | [Getting started](guide/getting-started.md) | A public C++20 API or CMake target changes |
| C++20 coding conventions, Highway SIMD isolation, and sanitizer verification | [C++ guide](../cpp/AGENTS.md) | A C++20 toolchain, style, or safety rule changes |
| Paired commit benchmarks, peer anchors (`yyjson`, `pugixml`), units, and worker contract | [Benchmark protocol](development/benchmarking.md) | A benchmark command, workload, unit, or anchor changes |
| Mechanical governance rules, Core Engine SLOC scopes, and boundary checks | [`policy.toml`](../policy.toml) | A directory layout, SLOC scope, or boundary rule changes |
| Unfinished work and planned language implementations | [Roadmap](../ROADMAP.md) | Work starts, lands, or is retired |
| Versioning, compatibility rules, and release tags | [Versions and releases](../RELEASING.md) | A release process or compatibility policy changes |
| PR validation, Conventional Commits, and DCO sign-off | [Contributing](../CONTRIBUTING.md) | Contributor workflow or acceptance criteria change |
| Automated PR review criteria | [Review rubric](../.agentic-review.md) | A review bar changes |
