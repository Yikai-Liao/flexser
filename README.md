# Velori

Velori provides C++20 parsing, serialization, and typed deserialization for XML, JSON, TOML, YAML, INI, and dotenv files. The public interface is available through <code>&lt;velori/velori.hpp&gt;</code>. Use the CMake target `velori::velori` to link Google Highway (zero external C parser dependencies).

```cpp
#include <velori/velori.hpp>

struct Endpoint {
    std::string_view host;
    uint16_t port = 8080;
    bool tls = true;
};

int main() {
    constexpr std::string_view input = R"({"host":"gateway","port":8443,"tls":true})";
    auto endpoint = velori::from_json<Endpoint>(input);
    if (!endpoint) return 1;

    std::string output;
    velori::to_json_into(*endpoint, output);

    auto doc = velori::json::parse(output);
    if (!doc) return 1;
    const auto port = doc->root()["port"];
    velori::Document moved = std::move(*doc);
    return port.as<int>() == 8443 ? 0 : 1;
}
```

## Ownership and typed access

A `Document` owns a fixed-address storage block. Moving it preserves existing `Node` and range handles. Destroying it, replacing its contents, or overwriting it with another document invalidates its handles. Keep borrowed input alive and unchanged while any node or input-backed view uses it. Parse a moved `std::string` for owned input.

The zero-tape JSON reader borrows plain strings and string keys from the input. Escapes that need storage return `UnbufferedEscapeInView` for view targets. Retain a parsed document and call `from_doc<T>(doc)` to access its decoded views. Calls that discard their document return the same error for views that would depend on its storage. String targets own their text.

Supported sequence containers provide `clear`, `push_back`, and const iteration. Maps use `std::string` or `std::string_view` keys and expose subscript insertion. The optional regression target configuration tests both key types with `ankerl::unordered_dense`. JSON typed decoding uses the JSON node kinds and checks integer and floating-point ranges.

## Format behavior

- XML DOM uses strict XML 1.0 rules by default. A native zero-dependency XML 1.0 and internal DTD processor handles XML declarations, encoded input, and entity expansion within a strict expansion budget. External entities remain unloaded. The DOM can preserve comments and whitespace through parse options. Pull and incremental streaming APIs retain their streaming contracts.
- TOML uses 1.0 table semantics and preserves local dates, local times, local date-times and offset date-times as distinct node kinds.
- YAML uses the 1.2 Core Schema, with `<<` merges as an extension. A document contains one root and represents mappings with scalar keys. Aliases expand within bounded depth and work limits. Alias cycles are rejected.
- INI uses inih-style sections, `=` or `:` assignment, full-line `#` and `;` comments, and whitespace-prefixed inline `;`. Velori extends this syntax with dotted sections, quoted keys and escaped strings. The DOM does not implement inih continuation callbacks. [inih](https://github.com/benhoyt/inih)
- dotenv uses dotenvy-style `export`, quoting, comments, and escapes. Parsing has no dependency on process environment and keeps dollar references as text. Velori also accepts legacy hyphenated and quoted keys. Use dotenvy's variable-name grammar for files shared with other parsers. [dotenvy](https://github.com/allan2/dotenvy)

## Build and verify

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DVELORI_BUILD_TESTS=ON -DVELORI_BUILD_BENCHMARKS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/velori_bench 150
```

The native architecture option defaults to OFF and applies to the benchmark executable. Enable `VELORI_BENCH_PEERS` and supply `VELORI_TOMLPLUSPLUS_INCLUDE` to compare against installed pugixml, simdjson, yyjson, and toml++. See [test and benchmark evidence](certification/README.md) and [architecture](ARCHITECTURE.md).
