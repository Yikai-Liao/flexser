# Releasing Flexser

## Package and tag scheme

| Crate | Git tag | Scope |
|---|---|---|
| `flexser` (`rust/flexser/`) | `vX.Y.Z` | Safe Rust crate (`flexser`), public module APIs, and `ArrowSchema` / `ArrowArray` C Data Interface |

`bench/rust` (`flexser-bench`) sets `publish = false` and is never published to crates.io.

## Versioning rules

Flexser follows Semantic Versioning (`MAJOR.MINOR.PATCH`):

- Breaking changes to public `flexser` types, traits, format module signatures, or documented wire-format semantics increment `MAJOR` (or `MINOR` while `0.x`).
- Backwards-compatible format additions, API extensions, and throughput improvements increment `MINOR` (or `PATCH` while `0.x`).
- Bug fixes and internal refactorings that preserve public contracts increment `PATCH`.

## Release checklist

1. Run `bun run --silent tools check`, `cargo fmt --all -- --check`, `cargo clippy --workspace --all-targets -- -D warnings`, and `cargo test --workspace`.
2. Build release binaries (`cargo build --release --workspace`), run `./target/release/flexser-bench-worker`, and verify `python3 conformance/check_against_oracles.py target/release/flexser_conformance` passes with zero mismatches.
3. Update `version` in `rust/flexser/Cargo.toml` (refreshing `Cargo.lock` via `cargo check --workspace`).
4. Create an annotated, signed-off tag (`git tag -a vX.Y.Z --cleanup=whitespace -F notes.md`) summarizing user-visible changes, fixes, and measured throughput/SLOC deltas, then push the tag.
