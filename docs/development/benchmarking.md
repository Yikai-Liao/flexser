# Benchmark protocol

Flexser uses [Foundry](https://github.com/Yikai-Liao/foundry) (`bun run --silent tools ...`) for paired revision comparisons, shuffled A/A-controlled peer anchor comparisons, and CI tracking. Raw measurements and local reports stay outside Git (`target/`, `bench/results/`).

## Physical units and operations

Every workload in [`bench/catalog.toml`](../../bench/catalog.toml) measures byte-stream parsing, validation, serialization, or columnar conversion using honest physical units (`unit = "bytes"`, `primary_display = "throughput"` -> `GB/s`) alongside paired time ratios (`timeRatio` / `speedup`). Synthetic `ops/s` metrics are forbidden.

| Operation ID | Scope | Reference anchor | Unit |
|---|---|---|---|
| `json_read` | JSON zero-copy DOM parse (`dom_catalog`, `dom_geometry`, `dom_utf8_feed`) & zero-heap `validate` (`validate_records`) | `serde_json` (`serde-json`) | `bytes` (`GB/s`) |
| `json_write` | JSON DOM compact serialization (`dom_catalog`, `dom_utf8_feed`) | `serde_json` (`serde-json`) | `bytes` (`GB/s`) |
| `xml_markup` | Strict XML / SVG DOM parse (`svg_strict_dom`) | `quick-xml` (`quick-xml`) | `bytes` (`GB/s`) |
| `multi_dialect` | TOML (`toml_dom`), YAML (`yaml_dom`), and MessagePack + Arrow C Data Interface (`msgpack_arrow_bridge`) | `serde_json` (`serde-json` on equivalent JSON payload) | `bytes` (`GB/s`) |

## Worker architecture

The pure-Rust `#![forbid(unsafe_code)]` benchmark worker lives in [`bench/rust/src/main.rs`](../../bench/rust/src/main.rs) with Foundry's zero-dependency `benchkit.ipc.v1` SDK in [`bench/rust/src/benchkit_sdk.rs`](../../bench/rust/src/benchkit_sdk.rs). Peer dependencies (`serde_json` and `quick-xml`) are isolated strictly inside [`bench/rust/Cargo.toml`](../../bench/rust/Cargo.toml) (`publish = false`) so [`rust/flexser/Cargo.toml`](../../rust/flexser/Cargo.toml) retains `fearless_simd` as its sole dependency.

```sh
# Build and smoke-verify all 10 cases and canonical logical digests directly
cargo build --release -p flexser-bench --bin flexser-bench-worker
./target/release/flexser-bench-worker
```

## Run an experiment

Run Foundry commands from the repository root:

```sh
# Preview the workload selection for a plan
bun run --silent tools plan local

# Paired A/B comparison against a baseline commit (e.g. HEAD or origin/main)
bun run --silent tools compare commit origin/main --plan local --out target/flexser-commit

# Shuffled A/A-controlled comparison against serde_json and quick-xml anchors
bun run --silent tools compare peers --blocks 3 --out target/flexser-peers

# Inspect Core Engine Production SLOC delta alongside performance changes
bun run --silent tools code origin/main --text
```

Plans live in [`bench/plans/local.toml`](../../bench/plans/local.toml) (fast local iteration) and [`bench/plans/continuous.toml`](../../bench/plans/continuous.toml) (CI PR and `main` tracking).

## Continuous tracking

- **Pull requests**: `.github/workflows/ci.yml` runs paired `pr-benchmarks` on `ubuntu-24.04-arm` (`language: rust`) against the exact PR base commit after `governance` and `test` pass.
- **Main branch**: pushes to `main` run shuffled peer-block tracking (`main-benchmarks`) and publish updated history and `preview.svg` to the orphan `benchmark-data` branch.
