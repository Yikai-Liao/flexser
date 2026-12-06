# Benchmark protocol

Flexser uses [Foundry](https://github.com/Yikai-Liao/foundry) (`bun run --silent tools ...`) for paired revision comparisons, shuffled A/A-controlled peer anchor comparisons, and CI tracking. Raw measurements and local reports stay outside Git (`target/`, `bench/results/`).

## Physical units and operations

Every workload in [`bench/catalog.toml`](../../bench/catalog.toml) measures byte-stream parsing, serialization, or columnar conversion using honest physical units (`unit = "bytes"`, `primary_display = "throughput"` -> `GB/s`) alongside paired time ratios (`timeRatio` / `speedup`). Synthetic `ops/s` metrics are forbidden.

| Operation ID | Scope | Reference anchor | Unit |
|---|---|---|---|
| `json_read` | JSON DOM & zero-staging typed parse | `yyjson` (malloc) & `yyjson-pool` | `bytes` (`GB/s`) |
| `json_write` | JSON DOM & typed serialize | `yyjson` | `bytes` (`GB/s`) |
| `xml_markup` | Strict XML / SVG DOM parse | `pugixml` | `bytes` (`GB/s`) |
| `multi_dialect` | TOML, YAML, MessagePack & Arrow columnar | `yyjson` | `bytes` (`GB/s`) |

## Worker architecture

The single benchmark worker lives in [`bench/cpp/worker.cpp`](../../bench/cpp/worker.cpp) with timing primitives in [`bench/cpp/benchkit.hpp`](../../bench/cpp/benchkit.hpp). Root [`CMakeLists.txt`](../../CMakeLists.txt) builds `flexser_bench_worker` when `-DFLEXSER_BUILD_BENCHMARKS=ON` is enabled, discovering `yyjson` and `pugixml` via `PkgConfig` with automatic `FetchContent` fallback.

```sh
# Smoke-check the compiled worker directly
cmake -B build -DCMAKE_BUILD_TYPE=Release -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_BENCHMARKS=ON
cmake --build build -j
./build/flexser_bench_worker
```

## Run an experiment

Run Foundry commands from the repository root:

```sh
# Preview the workload selection for a plan
bun run --silent tools plan local

# Paired A/B comparison against a baseline commit (e.g. HEAD or origin/main)
bun run --silent tools compare commit HEAD --pairs 12 --out target/flexser-commit

# Shuffled A/A-controlled comparison against yyjson and pugixml anchors
bun run --silent tools compare peers --blocks 4 --out target/flexser-peers

# Inspect Core Engine Production SLOC delta alongside performance changes
bun run --silent tools code origin/main --text
```

Plans live in [`bench/plans/local.toml`](../../bench/plans/local.toml) (fast local iteration) and [`bench/plans/continuous.toml`](../../bench/plans/continuous.toml) (CI PR and `main` tracking).

## Continuous tracking

- **Pull requests**: `.github/workflows/ci.yml` runs paired `pr-benchmarks` on `ubuntu-24.04-arm` against the exact PR base commit after `governance` and `test` pass.
- **Main branch**: pushes to `main` run shuffled peer-block tracking (`main-benchmarks`) and publish updated history and `preview.svg` to the orphan `benchmark-data` branch.
