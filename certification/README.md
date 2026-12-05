# Validation and benchmark evidence

Build with `-DFLEXSER_BUILD_TESTS=ON` to enable the regression, certification and conformance executables. The packaged `evidence` directory has native logs, conformance outcomes by fixture, cross-build records, and benchmark sample summaries. The HTML report is self-contained.

## Upstream fixtures

| Suite | Revision or archive |
| --- | --- |
| [JSONTestSuite](https://github.com/nst/JSONTestSuite) | `1ef36fa01286573e846ac449e8683f8833c5b26a` |
| [toml-test](https://github.com/toml-lang/toml-test) | `96fd088448ec0f4d9f061c730ed7854399c46faf` |
| [yaml-test-suite](https://github.com/yaml/yaml-test-suite/tree/data) | `6ad3d2c62885d82fc349026c136ef560838fdf3d`, data branch |
| [XML Conformance Test Suite](https://www.w3.org/XML/Test/) | `xmlts20130923.tar.gz`, expanded catalog |
| [ankerl unordered_dense](https://github.com/martinus/unordered_dense) | `6d8ee70d02c1aed774c0070129ced6e71dfaccbd` |

```sh
xmllint --nonet --noent xmlconf/xmlconf.xml > xmlconf/catalog-expanded.xml
python3 certification/run_conformance.py build/flexser_conformance \
  --json JSONTestSuite --toml toml-test --yaml yaml-test-suite \
  --xml-catalog xmlconf/catalog-expanded.xml --output conformance.json
python3 certification/check_against_oracles.py build/flexser_conformance
```

The conformance command exits nonzero when any checked case differs from the fixture. XML results measure accepted or rejected input, with external entities reported separately. The XML runner maps the 2013 catalog's misplaced `eduni/namespaces/misc/` entries to their archived location. YAML checks all included files and compares the single-JSON-value references separately. The TOML manifest also lists reference JSON files. The runner executes the 717 TOML inputs and compares each legal document with its reference.

The upstream TOML command was also executed at the pinned revision and accepted 208 valid inputs and rejected 509 invalid inputs.

```sh
go run ./cmd/toml-test test -toml=1.0.0 '-decoder=/path/to/build/flexser_conformance toml'
```

## Compiler and architecture coverage

Enable the dense-hash test with `-DFLEXSER_DENSE_TEST_INCLUDE=/path/to/unordered_dense/include`. Build a separate directory for each sanitizer. For example, use `-DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer"`, then run CTest. The release matrix uses GCC 16.2.1 and Clang 23.1.5 for ASan, UBSan and TSan. Zig 0.15.2 cross-compiles the CMake conformance executable for AArch64 Linux, RISC-V Linux, and x86-64 MinGW. The RV64GC build disables Highway's RVV target for scalar portability. The evidence files record targets that were run under emulation.

## Benchmarks

Build with `-DFLEXSER_BUILD_BENCHMARKS=ON -DFLEXSER_BENCH_PEERS=ON` and set `FLEXSER_TOMLPLUSPLUS_INCLUDE` to the directory containing `toml++/toml.hpp`. The peer run used pugixml 1.16, simdjson 5.2.0, yyjson 0.13.0, and toml++ `9cd09ed7cbbe48dcf00130540d556620b1b583e0`. Flexser linked Highway 1.4.0, libfyaml 0.9.6, and Expat 2.11.0.

```sh
taskset -c 6 ./build/flexser_bench 100 > benchmark.csv
python3 certification/render_report.py evidence Flexser-1.0-report.html
```

Inputs are generated in the benchmark source. Reused parsers report steady-state throughput. See the report for format and parser API differences. The same harness also compiled against the untouched v0.5 snapshot headers.


The performance follow-up uses the same benchmark source compiled against the v0.5 snapshot, the original 1.0 delivery and the optimized headers. Set `FLEXSER_BENCH_CASE` to a workload name to isolate it for `perf stat`. The paired comparison rotates build order on CPU 6 and reports the median of three run medians, measured in GB/s. Each run uses seven samples of 180 iterations. The raw records and cycle counters are under `evidence/paired`. The original v0.5 parser implements fewer syntax checks. Use the conformance evidence alongside its throughput figures.
