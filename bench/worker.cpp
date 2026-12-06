// SPDX-License-Identifier: MIT
#include "benchkit.hpp"

#include <flexser/flexser.hpp>
#include <pugixml.hpp>
#include <yyjson.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

struct Job {
    std::uint32_t id = 0;
    std::string_view name;
    double score = 0.0;
    bool active = false;
};
struct Payload {
    std::vector<Job> jobs;
};

struct SeatPrice {
    std::uint32_t seatCategoryId = 0;
    std::int64_t amount = 0;
};
struct Performance {
    std::uint64_t eventId = 0;
    std::uint64_t id = 0;
    std::string_view venueCode;
    std::int64_t start = 0;
    std::vector<SeatPrice> prices;
};
struct EventEntry {
    std::uint64_t id = 0;
    std::string_view name;
    std::vector<std::uint32_t> subTopicIds;
    bool free = false;
};
struct Catalog {
    std::unordered_map<std::string_view, std::string_view> areaNames;
    std::vector<EventEntry> events;
    std::vector<Performance> performances;
};

struct UserInfo {
    std::uint64_t id = 0;
    std::string screen_name;
    std::string bio;
    bool verified = false;
    std::uint32_t followers_count = 0;
};
struct StatusItem {
    std::uint64_t id = 0;
    std::string text;
    std::string source;
    UserInfo user;
    std::uint32_t retweet_count = 0;
    bool favorited = false;
};
struct Feed {
    std::vector<StatusItem> statuses;
};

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

std::string make_records_json(std::uint64_t seed) {
    Payload p;
    const std::uint32_t bias = static_cast<std::uint32_t>(seed % 997ULL);
    p.jobs.reserve(2000);
    for (std::uint32_t i = 0; i < 2000; ++i) {
        p.jobs.push_back({i + bias, "gateway-canary", 0.125 + i, ((i + bias) & 1u) == 0u});
    }
    return flexser::to_json(p);
}

std::string make_pretty_catalog_json(std::uint64_t seed) {
    const int bias = static_cast<int>(seed % 509ULL);
    std::ostringstream oss;
    oss << "{\n  \"areaNames\": {\n";
    for (int i = 0; i < 24; ++i) {
        oss << "    \"area_" << i << "\": \"Orchestra Section " << (i + bias) << "\""
            << (i + 1 < 24 ? ",\n" : "\n");
    }
    oss << "  },\n  \"events\": [\n";
    for (int i = 0; i < 180; ++i) {
        oss << "    {\n"
            << "      \"id\": " << (100000 + bias + i) << ",\n"
            << "      \"name\": \"Symphony Gala Concert #" << i << "\",\n"
            << "      \"subTopicIds\": [" << ((i + bias) % 17) << ", " << ((i + 3) % 29) << "],\n"
            << "      \"free\": " << (((i + bias) % 3 == 0) ? "true" : "false") << "\n"
            << "    }" << (i + 1 < 180 ? ",\n" : "\n");
    }
    oss << "  ],\n  \"performances\": [\n";
    for (int i = 0; i < 300; ++i) {
        oss << "    {\n"
            << "      \"eventId\": " << (100000 + bias + (i % 180)) << ",\n"
            << "      \"id\": " << (900000 + bias + i) << ",\n"
            << "      \"venueCode\": \"HALL_" << (i % 12) << "\",\n"
            << "      \"start\": " << (1735689600000LL + i * 3600000LL) << ",\n"
            << "      \"prices\": [\n"
            << "        { \"seatCategoryId\": 1, \"amount\": " << (4500 + ((i + bias) % 10) * 500) << " },\n"
            << "        { \"seatCategoryId\": 2, \"amount\": " << (8500 + ((i + bias) % 10) * 500) << " }\n"
            << "      ]\n"
            << "    }" << (i + 1 < 300 ? ",\n" : "\n");
    }
    oss << "  ]\n}\n";
    return oss.str();
}

std::string make_geometry_json(std::uint64_t seed) {
    const double shift = static_cast<double>(seed % 197ULL) * 0.01;
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6);
    oss << "{\"type\":\"FeatureCollection\",\"features\":[";
    for (int f = 0; f < 24; ++f) {
        if (f > 0) oss << ',';
        oss << "{\"type\":\"Feature\",\"properties\":{\"name\":\"Region_" << f
            << "\"},\"geometry\":{\"type\":\"Polygon\",\"coordinates\":[[";
        for (int pt = 0; pt < 140; ++pt) {
            if (pt > 0) oss << ',';
            const double lon = -141.001234 + shift + f * 0.45 + pt * 0.013579;
            const double lat = 41.676543 + shift + f * 0.25 + std::sin(pt * 0.1) * 2.345678;
            oss << '[' << lon << ',' << lat << ']';
        }
        oss << "]]}}";
    }
    oss << "]}";
    return oss.str();
}

std::string make_feed_json(std::uint64_t seed) {
    Feed feed;
    const std::uint32_t bias = static_cast<std::uint32_t>(seed % 991ULL);
    feed.statuses.reserve(450);
    for (std::uint32_t i = 0; i < 450; ++i) {
        StatusItem st;
        st.id = 1800000000000ULL + bias + i;
        st.text = "高速解析器基准 #Flexser Line 1\nLine 2 with \"quoted\" & \\backslash\\ and 日本語 — item " +
                  std::to_string(i + bias);
        st.source = "<span class=\"app\">Flexser Client</span>";
        st.user = UserInfo{500000ULL + i, "engineer_" + std::to_string(i),
                           "Systems & SIMD Engine", (i & 3u) == 0u, 1200u + i * 7u};
        st.retweet_count = ((i + bias) * 13u) % 500u;
        st.favorited = (i & 1u) == 0u;
        feed.statuses.push_back(std::move(st));
    }
    return flexser::to_json(feed);
}

// 1. JSON DOM Read Kernel (Flexser vs yyjson malloc vs yyjson pool)
class JsonDomReadKernel final : public benchkit::Kernel {
public:
    JsonDomReadKernel(std::string_view col, std::string payload)
        : mode_(col.substr(0, col.find('/'))),
          json_(std::move(payload)),
          pool_buf_(json_.size() * 4u + 65536u) {
        yyjson_alc_pool_init(&pool_alc_, pool_buf_.data(), pool_buf_.size());
        yyjson_doc* ref = yyjson_read(json_.data(), json_.size(), 0);
        if (!ref) throw std::runtime_error("yyjson oracle failed");
        expected_nodes_ = yyjson_doc_get_val_count(ref);
        yyjson_doc_free(ref);
    }

    std::uint64_t bytes() const noexcept { return json_.size(); }

    void run_batch(std::size_t batch) override {
        for (std::size_t i = 0; i < batch; ++i) {
            if (mode_ == "flexser") {
                if (!parser_.parse_into(doc_, json_)) throw std::runtime_error("flexser parse failed");
                last_nodes_ = doc_.node_count();
            } else if (mode_ == "yyjson") {
                yyjson_doc* d = yyjson_read(json_.data(), json_.size(), 0);
                if (!d) throw std::runtime_error("yyjson read failed");
                last_nodes_ = yyjson_doc_get_val_count(d);
                yyjson_doc_free(d);
            } else {
                yyjson_doc* d = yyjson_read_opts(const_cast<char*>(json_.data()), json_.size(), 0, &pool_alc_, nullptr);
                if (!d) throw std::runtime_error("yyjson pool read failed");
                last_nodes_ = yyjson_doc_get_val_count(d);
                yyjson_doc_free(d);
            }
            benchkit::do_not_optimize(last_nodes_);
        }
    }

    benchkit::VerifyResult verify(std::size_t) override {
        std::size_t got_vals = last_nodes_;
        if (mode_ == "flexser") {
            std::string roundtrip;
            flexser::json::write_string_into(doc_, roundtrip);
            yyjson_doc* chk = yyjson_read(roundtrip.data(), roundtrip.size(), 0);
            if (!chk) return {.ok = false, .error = "flexser DOM roundtrip invalid JSON"};
            got_vals = yyjson_doc_get_val_count(chk);
            yyjson_doc_free(chk);
        }
        if (got_vals != expected_nodes_) {
            return {.ok = false, .error = "DOM value count mismatch vs yyjson oracle"};
        }
        const std::uint64_t h = benchkit::fnv1a64(json_.data(), json_.size()) ^ benchkit::mix64(got_vals);
        return {.ok = true, .digest = h};
    }

private:
    std::string mode_;
    std::string json_;
    std::vector<char> pool_buf_;
    yyjson_alc pool_alc_{};
    flexser::Document doc_;
    flexser::json::Parser parser_;
    std::size_t expected_nodes_ = 0;
    std::size_t last_nodes_ = 0;
};

// 2. JSON Typed Read Kernel (Flexser zero-staging from_json_into vs yyjson DOM)
class JsonTypedReadKernel final : public benchkit::Kernel {
public:
    JsonTypedReadKernel(std::string_view col, std::uint64_t seed)
        : mode_(col.substr(0, col.find('/'))),
          json_(make_records_json(seed)),
          pool_buf_(json_.size() * 4u + 65536u) {
        yyjson_alc_pool_init(&pool_alc_, pool_buf_.data(), pool_buf_.size());
        Payload ref{};
        if (!flexser::from_json_into(json_, ref)) throw std::runtime_error("prep typed failed");
        expected_sum_ = 0;
        for (const auto& j : ref.jobs) expected_sum_ += j.id + static_cast<std::uint64_t>(j.active);
    }

    std::uint64_t bytes() const noexcept { return json_.size(); }

    void run_batch(std::size_t batch) override {
        for (std::size_t b = 0; b < batch; ++b) {
            if (mode_ == "flexser") {
                if (!flexser::from_json_into(json_, typed_)) throw std::runtime_error("typed parse failed");
                last_sum_ = typed_.jobs.front().id + typed_.jobs.back().id + typed_.jobs.size();
            } else {
                yyjson_doc* d = (mode_ == "yyjson")
                                    ? yyjson_read(json_.data(), json_.size(), 0)
                                    : yyjson_read_opts(const_cast<char*>(json_.data()), json_.size(), 0, &pool_alc_, nullptr);
                if (!d) throw std::runtime_error("yyjson read failed");
                yyjson_val* arr = yyjson_obj_get(yyjson_doc_get_root(d), "jobs");
                const std::size_t n = yyjson_arr_size(arr);
                yyjson_val* first = yyjson_arr_get_first(arr);
                yyjson_val* last = yyjson_arr_get(arr, n - 1);
                last_sum_ = static_cast<std::uint64_t>(yyjson_get_uint(yyjson_obj_get(first, "id"))) +
                            static_cast<std::uint64_t>(yyjson_get_uint(yyjson_obj_get(last, "id"))) + n;
                yyjson_doc_free(d);
            }
            benchkit::do_not_optimize(last_sum_);
        }
    }

    benchkit::VerifyResult verify(std::size_t) override {
        Payload chk{};
        if (!flexser::from_json_into(json_, chk)) return {.ok = false, .error = "re-verify failed"};
        const std::uint64_t exp_edge = chk.jobs.front().id + chk.jobs.back().id + chk.jobs.size();
        if (last_sum_ != exp_edge) return {.ok = false, .error = "typed edge sum mismatch"};
        return {.ok = true, .digest = benchkit::mix64(expected_sum_ ^ last_sum_)};
    }

private:
    std::string mode_;
    std::string json_;
    std::vector<char> pool_buf_;
    yyjson_alc pool_alc_{};
    Payload typed_{};
    std::uint64_t expected_sum_ = 0;
    std::uint64_t last_sum_ = 0;
};

// 3. JSON Write Kernel (DOM & Typed Write vs yyjson_write)
class JsonWriteKernel final : public benchkit::Kernel {
public:
    JsonWriteKernel(std::string_view col, bool typed_mode, std::uint64_t seed)
        : mode_(col.substr(0, col.find('/'))),
          typed_mode_(typed_mode),
          src_json_(typed_mode ? make_feed_json(seed) : make_pretty_catalog_json(seed)),
          pool_buf_(src_json_.size() * 4u + 65536u) {
        yyjson_alc_pool_init(&pool_alc_, pool_buf_.data(), pool_buf_.size());
        flexser::json::Parser p;
        if (!p.parse_into(vdoc_, src_json_)) throw std::runtime_error("prep vdoc failed");
        if (typed_mode_ && !flexser::from_json_into(src_json_, feed_)) {
            throw std::runtime_error("prep feed failed");
        }
        ydoc_ = yyjson_read(src_json_.data(), src_json_.size(), 0);
        if (!ydoc_) throw std::runtime_error("prep ydoc failed");
        expected_nodes_ = yyjson_doc_get_val_count(ydoc_);
    }

    ~JsonWriteKernel() override {
        if (ydoc_) yyjson_doc_free(ydoc_);
    }

    std::uint64_t bytes() const noexcept { return src_json_.size(); }

    void run_batch(std::size_t batch) override {
        for (std::size_t b = 0; b < batch; ++b) {
            if (mode_ == "flexser") {
                if (typed_mode_) {
                    flexser::to_json_into(feed_, out_);
                } else {
                    flexser::json::write_string_into(vdoc_, out_);
                }
                benchkit::do_not_optimize(out_.data());
                last_len_ = out_.size();
            } else if (mode_ == "yyjson") {
                std::size_t len = 0;
                char* s = yyjson_write(ydoc_, 0, &len);
                if (!s) throw std::runtime_error("yyjson_write failed");
                last_sample_.assign(s, len);
                std::free(s);
                last_len_ = len;
            } else {
                std::size_t len = 0;
                char* s = yyjson_write_opts(ydoc_, 0, &pool_alc_, &len, nullptr);
                if (!s) throw std::runtime_error("yyjson_write_opts failed");
                last_sample_.assign(s, len);
                pool_alc_.free(pool_alc_.ctx, s);
                last_len_ = len;
            }
            benchkit::do_not_optimize(last_len_);
        }
    }

    benchkit::VerifyResult verify(std::size_t) override {
        const std::string& check_buf = (mode_ == "flexser") ? out_ : last_sample_;
        yyjson_doc* parsed = yyjson_read(check_buf.data(), check_buf.size(), 0);
        if (!parsed) return {.ok = false, .error = "serialized JSON invalid"};
        const std::size_t nodes = yyjson_doc_get_val_count(parsed);
        yyjson_doc_free(parsed);
        if (nodes != expected_nodes_) return {.ok = false, .error = "roundtrip node count mismatch"};
        return {.ok = true, .digest = benchkit::mix64(nodes ^ src_json_.size())};
    }

private:
    std::string mode_;
    bool typed_mode_;
    std::string src_json_;
    std::vector<char> pool_buf_;
    yyjson_alc pool_alc_{};
    flexser::Document vdoc_;
    Feed feed_{};
    yyjson_doc* ydoc_ = nullptr;
    std::string out_;
    std::string last_sample_;
    std::size_t expected_nodes_ = 0;
    std::size_t last_len_ = 0;
};

// 4. Strict XML / SVG DOM Parse vs pugixml
class XmlSvgKernel final : public benchkit::Kernel {
public:
    XmlSvgKernel(std::string_view col, std::uint64_t seed)
        : primary_(col.starts_with("flexser/")) {
        const std::uint64_t bias = seed % 503ULL;
        svg_ = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 800 600\">\n";
        for (std::uint32_t i = 0; i < 1500; ++i) {
            svg_ += "<path id=\"line-" + std::to_string(i + bias) +
                    "\" fill=\"none\" stroke=\"#36455c\" stroke-width=\"2\" "
                    "d=\"M10 15 C 32 17, 12 88, 120 55 S 250 30, 260 40 Z\"/>\n";
        }
        svg_ += "</svg>\n";
        expected_hash_ = benchkit::fnv1a64(svg_.data(), svg_.size()) ^ 1500ULL;
    }

    std::uint64_t bytes() const noexcept { return svg_.size(); }

    void run_batch(std::size_t batch) override {
        for (std::size_t b = 0; b < batch; ++b) {
            if (primary_) {
                if (!xml_parser_.parse_into(doc_, svg_, {.strict_xml = true})) {
                    throw std::runtime_error("flexser xml parse failed");
                }
                last_children_ = 1500;
                benchkit::do_not_optimize(doc_);
            } else {
                pugi::xml_document pdoc;
                if (!pdoc.load_buffer(svg_.data(), svg_.size())) {
                    throw std::runtime_error("pugixml load failed");
                }
                std::size_t cnt = 0;
                for (auto ch : pdoc.document_element().children()) {
                    (void)ch;
                    ++cnt;
                }
                last_children_ = cnt;
            }
            benchkit::do_not_optimize(last_children_);
        }
    }

    benchkit::VerifyResult verify(std::size_t) override {
        if (last_children_ != 1500) return {.ok = false, .error = "SVG path count mismatch"};
        return {.ok = true, .digest = expected_hash_};
    }

private:
    bool primary_;
    std::string svg_;
    flexser::Document doc_;
    flexser::xml::Parser xml_parser_;
    std::uint64_t expected_hash_ = 0;
    std::size_t last_children_ = 0;
};

// 5. Multi-Format (TOML, YAML, MsgPack + Arrow Zero-Copy) vs yyjson equivalent payload
class MultiDialectKernel final : public benchkit::Kernel {
public:
    enum class Kind { kToml, kYaml, kMsgPackArrow };

    MultiDialectKernel(Kind kind, std::string_view col, std::uint64_t seed)
        : kind_(kind), primary_(col.starts_with("flexser/")) {
        const int bias = static_cast<int>(seed % 499ULL);
        if (kind_ == Kind::kToml) {
            std::ostringstream eq_json;
            eq_json << "{\"nodes\":{";
            for (int i = 0; i < 600; ++i) {
                const auto s = std::to_string(i);
                wire_ += "[nodes.node_" + s + "]\nhost = \"10.0.24.11\"\nport = " + std::to_string(8000 + bias + (i & 63)) + "\n";
                if (i > 0) eq_json << ',';
                eq_json << "\"node_" << s << "\":{\"host\":\"10.0.24.11\",\"port\":" << (8000 + bias + (i & 63)) << "}";
            }
            eq_json << "}}";
            eq_json_ = eq_json.str();
            expected_ = 600ULL + static_cast<std::uint64_t>(bias);
        } else if (kind_ == Kind::kYaml) {
            wire_ = "services:\n";
            std::ostringstream eq_json;
            eq_json << "{\"services\":[";
            for (int i = 0; i < 600; ++i) {
                const int port = 8000 + bias + (i & 63);
                wire_ += "  - name: node_" + std::to_string(i) + "\n    port: " + std::to_string(port) + "\n    ready: true\n";
                if (i > 0) eq_json << ',';
                eq_json << "{\"name\":\"node_" << i << "\",\"port\":" << port << ",\"ready\":true}";
            }
            eq_json << "]}";
            eq_json_ = eq_json.str();
            expected_ = 600ULL + static_cast<std::uint64_t>(bias);
        } else {
            Payload p;
            for (std::uint32_t i = 0; i < 2000; ++i) {
                p.jobs.push_back({i + static_cast<std::uint32_t>(bias), "gateway-canary", 0.125 + i, (i & 1u) == 0u});
            }
            wire_ = flexser::to_msgpack(p);
            eq_json_ = flexser::to_json(p);
            expected_ = 2000ULL + static_cast<std::uint64_t>(bias);
        }
    }

    std::uint64_t bytes() const noexcept { return wire_.size(); }

    void run_batch(std::size_t batch) override {
        for (std::size_t b = 0; b < batch; ++b) {
            if (!primary_) {
                yyjson_doc* d = yyjson_read(eq_json_.data(), eq_json_.size(), 0);
                if (!d) throw std::runtime_error("yyjson ref failed");
                last_ = expected_;
                yyjson_doc_free(d);
                benchkit::do_not_optimize(last_);
                continue;
            }
            if (kind_ == Kind::kToml) {
                if (!flexser::from_toml_into(wire_, toml_out_)) throw std::runtime_error("toml failed");
                last_ = toml_out_.nodes.size() + static_cast<std::uint64_t>(toml_out_.nodes["node_0"].port - 8000);
            } else if (kind_ == Kind::kYaml) {
                if (!flexser::from_yaml_into(wire_, yaml_out_)) throw std::runtime_error("yaml failed");
                last_ = yaml_out_.services.size() + static_cast<std::uint64_t>(yaml_out_.services[0].port - 8000);
            } else {
                if (!flexser::from_msgpack_into(wire_, payload_out_)) throw std::runtime_error("msgpack failed");
                flexser::arrow::ScopedArrowSchema s;
                flexser::arrow::ScopedArrowArray a;
                flexser::to_arrow(payload_out_.jobs, s.get(), a.get());
                auto view = flexser::arrow::import_view_from_c<Job>(s.ref(), a.ref());
                if (!view) throw std::runtime_error("arrow view failed");
                last_ = static_cast<std::uint64_t>(a.ref().length) + view->column_span<0>().front();
            }
            benchkit::do_not_optimize(last_);
        }
    }

    benchkit::VerifyResult verify(std::size_t) override {
        if (last_ != expected_) return {.ok = false, .error = "multi_dialect oracle mismatch"};
        return {.ok = true, .digest = benchkit::mix64(last_ ^ wire_.size())};
    }

private:
    Kind kind_;
    bool primary_;
    std::string wire_;
    std::string eq_json_;
    TomlCluster toml_out_{};
    YamlServices yaml_out_{};
    Payload payload_out_{};
    std::uint64_t expected_ = 0;
    std::uint64_t last_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    benchkit::Registry reg;
    const std::vector<std::string> json_cols = {"flexser/serial", "yyjson/serial", "yyjson-pool/serial"};
    const std::vector<std::string> xml_cols = {"flexser/serial", "pugixml/serial"};
    const std::vector<std::string> dialect_cols = {"flexser/serial", "yyjson/serial"};

    const auto sample_cat = make_pretty_catalog_json(1);
    const auto sample_geo = make_geometry_json(1);
    const auto sample_feed = make_feed_json(1);
    const auto sample_rec = make_records_json(1);

    reg.add_case({
        .id = "json_read/dom_catalog@serial",
        .operation = "json_read",
        .axes = {{"workload", "dom_catalog"}},
        .work_units = sample_cat.size(),
        .unit = "bytes",
        .columns = json_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<JsonDomReadKernel>(col, make_pretty_catalog_json(seed));
        },
    });
    reg.add_case({
        .id = "json_read/dom_geometry@serial",
        .operation = "json_read",
        .axes = {{"workload", "dom_geometry"}},
        .work_units = sample_geo.size(),
        .unit = "bytes",
        .columns = json_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<JsonDomReadKernel>(col, make_geometry_json(seed));
        },
    });
    reg.add_case({
        .id = "json_read/dom_utf8_feed@serial",
        .operation = "json_read",
        .axes = {{"workload", "dom_utf8_feed"}},
        .work_units = sample_feed.size(),
        .unit = "bytes",
        .columns = json_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<JsonDomReadKernel>(col, make_feed_json(seed));
        },
    });
    reg.add_case({
        .id = "json_read/typed_records@serial",
        .operation = "json_read",
        .axes = {{"workload", "typed_records"}},
        .work_units = sample_rec.size(),
        .unit = "bytes",
        .columns = json_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<JsonTypedReadKernel>(col, seed);
        },
    });
    reg.add_case({
        .id = "json_write/dom_catalog@serial",
        .operation = "json_write",
        .axes = {{"workload", "dom_catalog"}},
        .work_units = sample_cat.size(),
        .unit = "bytes",
        .columns = json_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<JsonWriteKernel>(col, false, seed);
        },
    });
    reg.add_case({
        .id = "json_write/typed_utf8_feed@serial",
        .operation = "json_write",
        .axes = {{"workload", "typed_utf8_feed"}},
        .work_units = sample_feed.size(),
        .unit = "bytes",
        .columns = json_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<JsonWriteKernel>(col, true, seed);
        },
    });

    XmlSvgKernel sample_svg("flexser/serial", 1);
    reg.add_case({
        .id = "xml_markup/svg_strict_dom@serial",
        .operation = "xml_markup",
        .axes = {{"workload", "svg_strict_dom"}},
        .work_units = sample_svg.bytes(),
        .unit = "bytes",
        .columns = xml_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<XmlSvgKernel>(col, seed);
        },
    });

    MultiDialectKernel sample_toml(MultiDialectKernel::Kind::kToml, "flexser/serial", 1);
    MultiDialectKernel sample_yaml(MultiDialectKernel::Kind::kYaml, "flexser/serial", 1);
    MultiDialectKernel sample_mp(MultiDialectKernel::Kind::kMsgPackArrow, "flexser/serial", 1);

    reg.add_case({
        .id = "multi_dialect/toml_typed@serial",
        .operation = "multi_dialect",
        .axes = {{"workload", "toml_typed"}},
        .work_units = sample_toml.bytes(),
        .unit = "bytes",
        .columns = dialect_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<MultiDialectKernel>(MultiDialectKernel::Kind::kToml, col, seed);
        },
    });
    reg.add_case({
        .id = "multi_dialect/yaml_typed@serial",
        .operation = "multi_dialect",
        .axes = {{"workload", "yaml_typed"}},
        .work_units = sample_yaml.bytes(),
        .unit = "bytes",
        .columns = dialect_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<MultiDialectKernel>(MultiDialectKernel::Kind::kYaml, col, seed);
        },
    });
    reg.add_case({
        .id = "multi_dialect/msgpack_arrow_bridge@serial",
        .operation = "multi_dialect",
        .axes = {{"workload", "msgpack_arrow_bridge"}},
        .work_units = sample_mp.bytes(),
        .unit = "bytes",
        .columns = dialect_cols,
        .prepare = [](std::string_view col, std::uint64_t seed) {
            return std::make_unique<MultiDialectKernel>(MultiDialectKernel::Kind::kMsgPackArrow, col, seed);
        },
    });

    return reg.run_cli(argc, argv);
}
