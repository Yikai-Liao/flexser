# Versions and releases

Each language implementation in Flexser is versioned and released independently so fixes in one language do not block another.

| Package | Tag format | Identifies |
|---|---|---|
| C++20 library (`cpp/`) | `cpp/vX.Y.Z` | C++20 static library (`flexser::flexser`), public headers, and CMake build |
| Rust crate (`rust/flexser/`, planned) | `rust/vX.Y.Z` | Native Rust crate API, core engine, and format adapters |
| Repository | Full Git commit | All implementations, conformance suites, docs, and benchmarks together |

- Bump only the package whose shipped contents changed. Documentation or benchmark changes alone do not cut a library release.
- Track cross-language issues separately per language until each implementation is validated against [`conformance/semantics.md`](conformance/semantics.md).

## Compatibility

| Change | From 1.0 | During 0.x |
|---|---|---|
| Bug fix or internal optimization keeping all public contracts | Patch | Patch |
| New public format, API, or option | Minor | Minor |
| Breaking API or semantic change | Major | Minor, with migration notes |

## Release checklist

1. Confirm all CI jobs (`governance`, `test` across macOS ARM64 and Linux x86_64 + ASan/UBSan, and benchmarks) are green at the release commit.
2. Run `python3 conformance/check_against_oracles.py build/cpp/flexser_conformance` and confirm zero conformance regressions.
3. Update version numbers in `CMakeLists.txt` and `cpp/CMakeLists.txt` (or `rust/flexser/Cargo.toml` once Rust lands) and verify the `README.md` status table.
4. Create an annotated, signed-off tag (`git tag -a cpp/vX.Y.Z --cleanup=whitespace -F notes.md`) summarizing user-visible changes, fixes, and measured performance changes, then push the tag.
