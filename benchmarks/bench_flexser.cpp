// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#ifdef FLEXSER_BENCH_PEERS
#include <pugixml.hpp>
#include <simdjson.h>
#include <toml++/toml.hpp>
#include <yyjson.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <unordered_map>

namespace {

struct Job {
    uint32_t id;
    std::string_view name;
    double score;
    bool active;
};

struct Payload { std::vector<Job> jobs; };

struct NodeEndpoint {
    std::string_view host;
    int port = 0;
};

struct TomlCluster {
    std::unordered_map<std::string_view, NodeEndpoint> nodes;
};

struct YamlService {
    std::string_view name;
    int port = 0;
    bool ready = false;
};

struct YamlServices {
    std::vector<YamlService> services;
};

struct BencodeItem {
    int64_t id;
    std::string_view name;
    int64_t size;
};

struct BencodeCatalog {
    std::vector<BencodeItem> items;
};

volatile size_t observable = 0;

template <typename Fn>
void measure(std::string_view workload, std::string_view engine, size_t bytes, int iterations, Fn&& fn) {
    if (const char* selected = std::getenv("FLEXSER_BENCH_CASE"); selected && workload != selected) return;
    if (const char* selected = std::getenv("FLEXSER_BENCH_ENGINE"); selected && engine != selected) return;
    for (int i = 0; i < 5; ++i) observable = observable + fn();
    std::array<double, 7> samples{};
    for (double& sample : samples) {
        const auto begin = std::chrono::steady_clock::now();
        size_t count = 0;
        for (int i = 0; i < iterations; ++i) count += fn();
        const double time = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        observable = observable + count;
        sample = static_cast<double>(bytes) * iterations / (time * 1.e9);
    }
    std::sort(samples.begin(), samples.end());
    std::cout << workload << ',' << engine << ',' << bytes << ',' << iterations << ','
              << std::fixed << std::setprecision(5) << samples[3] << ',' << samples.front() << ',' << samples.back() << '\n';
}

void require(bool success) {
    if (!success) std::abort();
}

} // namespace

int main(int argc, char** argv) {
    const int iterations = argc == 2 ? std::max(1, std::atoi(argv[1])) : 150;
    std::cout << "workload,engine,bytes,iterations,median_gbs,min_gbs,max_gbs\n";
    std::cerr << "Flexser SIMD target " << flexser::simd_target() << '\n';

    std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 800 600\">\n";
    Payload payload;
    BencodeCatalog ben_cat;
    std::string toml, flat_yaml, block_yaml = "services:\n";
    for (uint32_t i = 0; i < 4000; ++i) {
        const auto id = std::to_string(i);
        svg += "<path id=\"line-" + id +
               "\" fill=\"none\" stroke=\"#36455c\" stroke-width=\"2\" opacity=\"0.85\" "
               "d=\"M10 15 C 32 17, 12 88, 120 55 S 250 30, 260 40 Z\"/>\n";
        payload.jobs.push_back({i, "gateway-canary", 0.125 + i, (i & 1) == 0});
        ben_cat.items.push_back({static_cast<int64_t>(i), "gateway-canary", 262144 + static_cast<int64_t>(i)});
        if (i < 256) flat_yaml += "node_" + id + ": ready\n";
        if (i < 1200) {
            toml += "[nodes.node_" + id + "]\nhost = \"10.0.24.11\"\nport = 8443\n";
            block_yaml += "  - name: node_" + id + "\n    port: 8443\n    ready: true\n";
        }
    }
    svg += "</svg>\n";
    const std::string json = flexser::to_json(payload);
    const std::string msgpack_wire = flexser::to_msgpack(payload);
    const std::string bencode_wire = flexser::to_bencode(ben_cat);

    // Compute exact Arrow columnar wire bytes (`id` u32 + `name` offsets/utf8 + `score` f64 + `active` bitmask)
    flexser::arrow::ScopedArrowSchema arrow_schema;
    flexser::arrow::ScopedArrowArray arrow_array;
    flexser::to_arrow(payload.jobs, arrow_schema.get(), arrow_array.get());
    const size_t arrow_bytes =
        payload.jobs.size() * (sizeof(uint32_t) + sizeof(int32_t) + 14u + sizeof(double)) +
        ((payload.jobs.size() + 7u) / 8u);

    flexser::Document document;
    flexser::xml::Parser xml_parser;
    flexser::json::Parser json_parser;
    flexser::toml::Parser toml_parser;
    flexser::yaml::Parser yaml_parser;
    Payload typed;
    TomlCluster toml_typed;
    YamlServices yaml_typed;
    BencodeCatalog ben_typed;
    std::vector<Job> arrow_rows;
    std::string output;

    measure("SVG paths", "Flexser strict DOM", svg.size(), iterations, [&] {
        require(bool(xml_parser.parse_into(document, svg, {.strict_xml = true})));
        return document.node_count();
    });
#ifdef FLEXSER_BENCH_PEERS
    measure("SVG paths", "pugixml DOM", svg.size(), iterations, [&] {
        pugi::xml_document doc;
        require(bool(doc.load_buffer(svg.data(), svg.size())));
        return static_cast<size_t>(bool(doc.document_element()));
    });
#endif
    measure("JSON records", "Flexser DOM", json.size(), iterations, [&] {
        require(bool(json_parser.parse_into(document, json)));
        return document.node_count();
    });
    measure("JSON records", "Flexser typed", json.size(), iterations, [&] {
        require(bool(flexser::from_json_into(json, typed)));
        return typed.jobs.size();
    });
#ifdef FLEXSER_BENCH_PEERS
    const simdjson::padded_string padded(json);
    simdjson::dom::parser simd_parser;
    measure("JSON records", "simdjson DOM", json.size(), iterations, [&] {
        simdjson::dom::element root;
        require(simd_parser.parse(padded).get(root) == simdjson::SUCCESS);
        return static_cast<size_t>(root.is_object());
    });
    measure("JSON records", "yyjson DOM", json.size(), iterations, [&] {
        yyjson_doc* doc = yyjson_read(json.data(), json.size(), 0);
        require(doc != nullptr);
        const auto count = yyjson_doc_get_val_count(doc);
        yyjson_doc_free(doc);
        return count;
    });
#endif
    measure("JSON output", "Flexser string reuse", json.size(), iterations, [&] {
        flexser::to_json_into(payload, output);
        return output.size();
    });
    measure("TOML tables", "Flexser DOM", toml.size(), iterations, [&] {
        require(bool(toml_parser.parse_into(document, toml)));
        return document.node_count();
    });
    measure("TOML tables", "Flexser typed", toml.size(), iterations, [&] {
        require(bool(flexser::from_toml_into(toml, toml_typed)));
        return toml_typed.nodes.size();
    });
#ifdef FLEXSER_BENCH_PEERS
    measure("TOML tables", "toml++ DOM", toml.size(), iterations, [&] {
        const auto doc = toml::parse(toml);
        return doc.size();
    });
#endif
    measure("YAML flat map", "Flexser SIMD", flat_yaml.size(), iterations, [&] {
        require(bool(yaml_parser.parse_into(document, flat_yaml)));
        return document.node_count();
    });
    measure("YAML sequence", "Flexser DOM", block_yaml.size(), iterations, [&] {
        require(bool(yaml_parser.parse_into(document, block_yaml)));
        return document.node_count();
    });
    measure("YAML sequence", "Flexser typed", block_yaml.size(), iterations, [&] {
        require(bool(flexser::from_yaml_into(block_yaml, yaml_typed)));
        return yaml_typed.services.size();
    });
    measure("Bencode catalog", "Flexser typed", bencode_wire.size(), iterations, [&] {
        require(bool(flexser::from_bencode_into(bencode_wire, ben_typed)));
        return ben_typed.items.size();
    });
    measure("Bencode catalog", "Flexser output", bencode_wire.size(), iterations, [&] {
        flexser::to_bencode_into(ben_cat, output);
        return output.size();
    });
    measure("MsgPack records", "Flexser typed", msgpack_wire.size(), iterations, [&] {
        require(bool(flexser::from_msgpack_into(msgpack_wire, typed)));
        return typed.jobs.size();
    });
    measure("MsgPack records", "Flexser output", msgpack_wire.size(), iterations, [&] {
        flexser::to_msgpack_into(payload, output);
        return output.size();
    });
    measure("Arrow columnar", "Flexser zero-copy view", arrow_bytes, iterations, [&] {
        auto view = flexser::arrow::import_view_from_c<Job>(arrow_schema.ref(), arrow_array.ref());
        require(bool(view));
        const auto ids = view->column_span<0>();
        return static_cast<size_t>(ids.front() + ids.back() + view->string_at<1>(2000).size());
    });
    measure("Arrow columnar", "Flexser AoS materialize", arrow_bytes, iterations, [&] {
        require(bool(flexser::from_arrow_into(arrow_schema.ref(), arrow_array.ref(), arrow_rows)));
        return arrow_rows.size();
    });
    measure("Arrow columnar", "Flexser SoA export", arrow_bytes, iterations, [&] {
        flexser::arrow::ScopedArrowSchema s;
        flexser::arrow::ScopedArrowArray a;
        flexser::to_arrow(payload.jobs, s.get(), a.get());
        return static_cast<size_t>(a.ref().length);
    });

    return 0;
}
