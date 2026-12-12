# Contributing to Flexser

## Prerequisites

Use Rust 1.89+ (Edition 2024, with `rustfmt` and `clippy`), Python 3.11+ (for differential conformance oracles), and the Bun version pinned in `package.json`. Install Foundry governance and benchmark dependencies with `bun install --frozen-lockfile`; `bun.lock` is the sole JavaScript lockfile.

## Before changing code

Read [shared semantics](conformance/semantics.md), the [engine reference](docs/design/engine.md), the [proposal gate](docs/proposals/README.md), and [`AGENTS.md`](AGENTS.md) before modifying code:

1. Keep `rust/flexser/src/core/` and all 15 byte-wire format modules under `#[forbid(unsafe_code)]`, with `fearless_simd` confined strictly to `rust/flexser/src/core/` and `fearless_simd = "1.3"` as the sole dependency of `rust/flexser/Cargo.toml`.
2. Any new `core/` file, public type/trait, or config field/variant requires an approved proposal in [`docs/proposals/`](docs/proposals/README.md) satisfying all six anti-disguise laws (`>= 2` live shipped format consumers and whole-crate SLOC conservation).
3. Update relevant documentation (`docs/`, `conformance/semantics.md`, `//!` module headers) in the same commit as any structural or behavioral change, and remove superseded code paths completely.

## Required local checks

Run all verification gates from the repository root before opening a pull request:

```sh
# 1. Mechanical governance (SPDX headers, symlinks, boundaries, and SLOC caps)
bun run --silent tools check

# 2. Formatting, strict Clippy warnings-as-errors, and full workspace tests
cargo fmt --all -- --check
cargo clippy --workspace --all-targets -- -D warnings
cargo test --workspace

# 3. Release benchmark worker smoke verification & Python differential oracles
cargo build --release --workspace
./target/release/flexser-bench-worker
python3 conformance/check_against_oracles.py target/release/flexser_conformance

# 4. Paired benchmark check & Core Engine SLOC delta against origin/main
bun run --silent tools compare commit origin/main --plan local --out target/flexser-commit
bun run --silent tools code origin/main --text
```

## Commits and pull requests

- Sign off every commit under the Developer Certificate of Origin (`git commit -s`).
- Format commit titles with Conventional Commits (`<type>(<single-scope>): <imperative summary>`, `<= 64` characters).
- Keep pull requests small and atomic (one mechanism per PR).
