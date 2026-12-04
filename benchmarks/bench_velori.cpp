// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#include <velori/velori.hpp>

#ifdef VELORI_BENCH_PEERS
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

namespace {

struct Job {
    uint32_t id;
    std::string_view name;
    double score;
    bool active;
};

struct Payload { std::vector<Job> jobs; };

volatile size_t observable = 0;

template <typename Fn>
void measure(std::string_view workload, std::string_view engine, size_t bytes, int iterations, Fn&& fn) {
    if (const char* selected = std::getenv("VELORI_BENCH_CASE"); selected && workload != selected) return;
    if (const char* selected = std::getenv("VELORI_BENCH_ENGINE"); selected && engine != selected) return;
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
    std::cerr << "Velori SIMD target " << velori::simd_target() << '\n';

    std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 800 600\">\n";
    Payload payload;
    std::string toml, flat_yaml, block_yaml = "services:\n";
    for (uint32_t i = 0; i < 4000; ++i) {
        const auto id = std::to_string(i);
        svg += "<path id=\"line-" + id +
               "\" fill=\"none\" stroke=\"#36455c\" stroke-width=\"2\" opacity=\"0.85\" "
               "d=\"M10 15 C 32 17, 12 88, 120 55 S 250 30, 260 40 Z\"/>\n";
        payload.jobs.push_back({i, "gateway-canary", 0.125 + i, (i & 1) == 0});
        if (i < 256) flat_yaml += "node_" + id + ": ready\n";
        if (i < 1200) {
            toml += "[nodes.node_" + id + "]\nhost = \"10.0.24.11\"\nport = 8443\n";
            block_yaml += "  - name: node_" + id + "\n    port: 8443\n    ready: true\n";
        }
    }
    svg += "</svg>\n";
    const std::string json = velori::to_json(payload);

    velori::Document document;
    velori::xml::Parser xml_parser;
    velori::json::Parser json_parser;
    velori::toml::Parser toml_parser;
    velori::yaml::Parser yaml_parser;
    Payload typed;
    std::string output;

    measure("SVG paths", "Velori strict DOM", svg.size(), iterations, [&] {
        require(bool(xml_parser.parse_into(document, svg, {.strict_xml = true})));
        return document.node_count();
    });
#ifdef VELORI_BENCH_PEERS
    measure("SVG paths", "pugixml DOM", svg.size(), iterations, [&] {
        pugi::xml_document doc;
        require(bool(doc.load_buffer(svg.data(), svg.size())));
        return static_cast<size_t>(bool(doc.document_element()));
    });
#endif
    measure("JSON records", "Velori DOM", json.size(), iterations, [&] {
        require(bool(json_parser.parse_into(document, json)));
        return document.node_count();
    });
    measure("JSON records", "Velori typed", json.size(), iterations, [&] {
        require(bool(velori::from_json_into(json, typed)));
        return typed.jobs.size();
    });
#ifdef VELORI_BENCH_PEERS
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
    measure("JSON output", "Velori string reuse", json.size(), iterations, [&] {
        velori::to_json_into(payload, output);
        return output.size();
    });
    measure("TOML tables", "Velori DOM", toml.size(), iterations, [&] {
        require(bool(toml_parser.parse_into(document, toml)));
        return document.node_count();
    });
#ifdef VELORI_BENCH_PEERS
    measure("TOML tables", "toml++ DOM", toml.size(), iterations, [&] {
        const auto doc = toml::parse(toml);
        return doc.size();
    });
#endif
    measure("YAML flat map", "Velori SIMD", flat_yaml.size(), iterations, [&] {
        require(bool(yaml_parser.parse_into(document, flat_yaml)));
        return document.node_count();
    });
    measure("YAML sequence", "Velori DOM", block_yaml.size(), iterations, [&] {
        require(bool(yaml_parser.parse_into(document, block_yaml)));
        return document.node_count();
    });

    return 0;
}
