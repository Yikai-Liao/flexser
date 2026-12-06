# Getting started

This guide shows how to add Flexser to a CMake C++20 project and use its unified multi-format, binary, and Apache Arrow C Data Interface APIs. For wire-format guarantees and zero-copy lifetime rules, see [shared semantics](../../conformance/semantics.md).

## Add Flexser via CMake

Flexser builds as a single static library (`flexser::flexser`, C++20). Public headers under `<flexser/flexser.hpp>` have zero `<hwy/highway.h>` leakage; Google Highway is compiled privately inside `flexser`.

```cmake
include(FetchContent)
FetchContent_Declare(
  flexser
  GIT_REPOSITORY https://github.com/Yikai-Liao/flexser.git
  GIT_TAG        main
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(flexser)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE flexser::flexser)
```

If Google Highway (`hwy`) is installed on your system (e.g., via Homebrew or `libhwy-dev`), CMake picks it up through `find_package(hwy CONFIG QUIET)`; otherwise it fetches Highway `1.2.0` automatically. Pass `-DFLEXSER_NATIVE_ARCH=ON` to tune SIMD kernels for the host CPU.

## Decode, transcode, and export to Arrow

```cpp
#include <flexser/flexser.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct Endpoint {
    std::string_view host;
    std::uint16_t port = 8080;
    bool tls = true;
};

int main() {
    constexpr std::string_view input = R"({"host":"gateway","port":8443,"tls":true})";
    auto endpoint = flexser::from_json<Endpoint>(input);
    if (!endpoint) return 1;

    // Cross-dialect serialization & zero-copy binary round-trip
    const std::string mp = flexser::to_msgpack(*endpoint);
    auto from_mp = flexser::from_msgpack<Endpoint>(mp);
    if (!from_mp || from_mp->port != 8443) return 1;

    // Zero-dependency Apache Arrow C Data Interface (ArrowSchema + ArrowArray)
    std::vector<Endpoint> cluster{*endpoint, *from_mp};
    flexser::arrow::ScopedArrowSchema schema;
    flexser::arrow::ScopedArrowArray array;
    flexser::to_arrow(cluster, schema.get(), array.get());
    auto view = flexser::arrow::import_view_from_c<Endpoint>(schema.ref(), array.ref());
    return (view && view->column_span<1>()[0] == 8443) ? 0 : 1;
}
```

## DOM parsing and XPath

```cpp
#include <flexser/flexser.hpp>

#include <string_view>

int main() {
    constexpr std::string_view xml = R"(<cfg><node id="a">42</node><node id="b">99</node></cfg>)";
    auto doc = flexser::parse_xml(xml);
    if (!doc) return 1;

    auto query = flexser::xpath::compile("/cfg/node[@id='b']");
    auto matches = query.evaluate(*doc);
    return (!matches.empty() && matches[0].as<int>() == 99) ? 0 : 1;
}
```

## Supported formats and entry points

All 15 format bindings are included through `<flexser/flexser.hpp>` and expose consistent `parse_<fmt>`, `from_<fmt><T>`, and `to_<fmt>` entry points (plus streaming transcoding via `flexser::dialect::transcode<SrcDialect, DstEmitter>`):

| Format | Entry points | Specification |
|---|---|---|
| JSON | `parse_json`, `from_json<T>`, `to_json` | RFC 8259 |
| JSON5 / HJSON | `parse_json5`, `from_json5<T>`, `parse_hjson`, `from_hjson<T>` | JSON5, HJSON |
| XML 1.0 + XPath | `parse_xml`, `from_xml<T>`, `to_xml`, `xml::PullParser`, `xml::StreamReader`, `xpath::compile` | W3C XML 1.0 (5th Ed.) |
| TOML | `parse_toml`, `from_toml<T>`, `to_toml` | TOML v1.0.0 |
| YAML | `parse_yaml`, `from_yaml<T>`, `to_yaml` | YAML 1.2.2 Core Schema + `<<` |
| INI / dotenv / `.properties` / Git config / DEB822 | `parse_ini`, `parse_env`, `parse_properties`, `parse_gitconfig`, `parse_deb822` (and typed `from_*` / `to_*`) | `inih`, `dotenvy`, Java `.properties`, Git config, Debian DEB822 |
| CSV | `parse_csv`, `from_csv<T>`, `to_csv` | RFC 4180 |
| Bencode | `parse_bencode`, `from_bencode<T>`, `to_bencode` | Canonical BEP-0003 |
| MessagePack | `parse_msgpack`, `from_msgpack<T>`, `to_msgpack` | MessagePack spec |
| Apache Arrow | `to_arrow`, `from_arrow<T>`, `arrow::RecordBatch<T>`, `arrow::import_view_from_c<T>` | Apache Arrow C Data Interface |

## Lifetimes at a glance

Keep borrowed buffers alive while any `Document`, `Node`, `std::string_view`, or `std::span<const std::byte>` view references them. Pass an rvalue `std::string&&` to `parse_*` when you want `Document` to take ownership. Direct typed decoding from rvalue buffers into view fields fails safely with `ErrorCode::UnbufferedEscapeInView` — see [ownership and lifetimes](../../conformance/semantics.md#ownership-tape-layout-and-zero-copy-lifetimes).
