# Contributing to Flexser

Bug reports, conformance edge cases, benchmark measurements on additional CPUs, and AI-assisted contributions are welcome as long as a person has reviewed the change and takes responsibility for it.

## Development setup

Use a C++20 compiler (Clang or GCC), CMake 3.21+, and the Bun version pinned in `package.json`. Install Foundry tooling dependencies with `bun install --frozen-lockfile`; `bun.lock` is the only JavaScript lockfile.

### Core engine and format changes

Read [shared semantics](conformance/semantics.md), the [engine reference](docs/design/engine.md), and [C++ rules](cpp/AGENTS.md) before modifying code:

1. Identify the owning mechanism in `cpp/include/flexser/core/` or `cpp/src/core/` rather than duplicating logic into format headers.
2. Make the smallest complete change that preserves single-pass local deopt, zero Highway SIMD leakage outside `cpp/src/core/`, and zero-copy lifetime safety.
3. Add focused regression tests under `cpp/tests/` (including malformed input rejection and rvalue `std::string&&` lifetime checks).
4. Update the single owner in [`docs/README.md`](docs/README.md#who-owns-what) when a public guarantee or architectural boundary changes.

### Validation

Run the applicable local checks before opening a pull request:

```sh
# 1. Governance boundaries and Core Engine Production SLOC
bun run --silent tools check
bun run --silent tools code origin/main --text

# 2. Release build, CTest suite, and benchmark worker smoke check
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DFLEXSER_NATIVE_ARCH=ON -DFLEXSER_BUILD_TESTS=ON -DFLEXSER_BUILD_BENCHMARKS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/flexser_bench_worker

# 3. ASan + UBSan verification
cmake -B build-san -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DFLEXSER_BUILD_TESTS=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build-san -j
ctest --test-dir build-san --output-on-failure

# 4. Differential conformance & Z3 formal invariant proofs
python3 conformance/check_against_oracles.py build/cpp/flexser_conformance
python3 conformance/formal/verify_invariants.py build/cpp/flexser_conformance
```

Remove local `build/`, `build-san/`, and `target/` directories before committing, and verify `git status -sb` is clean.

## Performance changes

Measure performance-sensitive engine changes with Foundry's paired workflow ([benchmark protocol](docs/development/benchmarking.md#run-an-experiment)) and compare throughput gains against Core Engine Production SLOC delta (`bun run --silent tools code origin/main --text`). Pull requests are gated by hosted paired benchmarks on `ubuntu-24.04-arm`.

## Commit messages and DCO sign-off

Use [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/): `type(scope): summary` (imperative lowercase title, no trailing period, at most 64 characters). Common types are `feat`, `fix`, `perf`, `refactor`, `docs`, `test`, `ci`, `build`, `chore`, and `revert`.

Every commit must include a `Signed-off-by` trailer certifying the [Developer Certificate of Origin 1.1](https://developercertificate.org/):

```sh
git commit -s
```

## License

Contributions are licensed under the [MIT License](LICENSE). New files covered by `policy.toml` carry `SPDX-License-Identifier: MIT`.
