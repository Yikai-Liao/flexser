#include <flexser/flexser.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

int g_checks_passed = 0;

void fail_check(const char* expr, const char* file, int line) {
    std::fprintf(stderr, "[CERT FAIL] %s:%d: assertion failed: %s\n", file, line, expr);
    std::fflush(stderr);
    std::abort();
}

#define CERT_CHECK(expr)                                      \
    do {                                                      \
        if (!(expr)) {                                        \
            fail_check(#expr, __FILE__, __LINE__);            \
        }                                                     \
        ++g_checks_passed;                                    \
    } while (false)

bool approx_eq(double a, double b, double eps = 1e-9) noexcept {
    return std::fabs(a - b) <= eps;
}

// ============================================================================
// Scenario 1: Streaming & Arbitrary-Chunk XML Parsing
// ============================================================================
struct RecordedEvent {
    flexser::xml::EventKind kind{};
    std::string name;
    std::string body;
    std::vector<std::pair<std::string, std::string>> attrs;

    bool operator==(const RecordedEvent& o) const = default;
};

void record_pull_event(const flexser::xml::PullEvent& ev, std::vector<RecordedEvent>& out) {
    RecordedEvent rec{};
    rec.kind = ev.kind;
    rec.name.assign(ev.name);
    if (ev.kind == flexser::xml::EventKind::Text) {
        rec.body.assign(ev.unescaped_text());
    } else {
        rec.body.assign(ev.text);
    }
    for (flexser::Attribute a : ev.attributes()) {
        rec.attrs.emplace_back(std::string(a.name()), std::string(a.value()));
    }
    out.push_back(std::move(rec));
}

void test_scenario_1_streaming() {
    // Build >6.5 KiB XML with UTF-8 BOM, PI, comments, CDATA, &amp;, &#x1F680;, etc.
    std::string xml = "\xEF\xBB\xBF";
    xml += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml += "<!-- prologue comment with <fake> &amp; markers -->\n";
    xml += "<stream version=\"1.0\" title=\"Flexser &amp; Rocket &#x1F680;\">\n";
    for (int i = 0; i < 75; ++i) {
        xml += "  <frame seq=\"" + std::to_string(i) +
               "\" label=\"pkt-" + std::to_string(i) + " &amp; &#x1F680;\">";
        xml += "Payload #" + std::to_string(i) + " &lt;ok&gt; &amp; &#x1F680; &#65;";
        xml += "</frame>\n";
        if (i == 37) {
            xml += "  <!-- mid-stream checkpoint comment -->\n";
            xml += "  <raw><![CDATA[<unparsed attr='1'> &amp; &#x1F680; [[keep]]]]></raw>\n";
            xml += "  <marker empty=\"true\" quote=\"&quot;hi&apos;\"/>\n";
        }
    }
    xml += "</stream>\n";
    CERT_CHECK(xml.size() > 6500);

    // Reference event log via contiguous PullParser
    std::vector<RecordedEvent> baseline;
    {
        flexser::xml::PullParser pull(std::string_view{xml});
        while (true) {
            flexser::xml::PullEvent ev = pull.next();
            if (ev.kind == flexser::xml::EventKind::Eof) break;
            CERT_CHECK(ev.kind != flexser::xml::EventKind::Error);
            record_pull_event(ev, baseline);
        }
        CERT_CHECK(!pull.has_error());
    }
    CERT_CHECK(baseline.size() > 230);

    // Verify BOM skipped, comment/CDATA preserved, and entities (&amp; + &#x1F680;) decoded
    const std::string rocket_utf8 = "\xF0\x9F\x9A\x80";
    bool saw_comment = false;
    bool saw_cdata = false;
    bool saw_rocket_attr = false;
    bool saw_rocket_text = false;
    for (const auto& e : baseline) {
        if (e.kind == flexser::xml::EventKind::Comment &&
            e.body.find("prologue comment") != std::string::npos) {
            saw_comment = true;
        }
        if (e.kind == flexser::xml::EventKind::CData &&
            e.body == "<unparsed attr='1'> &amp; &#x1F680; [[keep]]") {
            saw_cdata = true;
        }
        if (e.kind == flexser::xml::EventKind::StartElement && e.name == "stream") {
            for (const auto& [k, v] : e.attrs) {
                if (k == "title" && v == "Flexser & Rocket " + rocket_utf8) {
                    saw_rocket_attr = true;
                }
            }
        }
        if (e.kind == flexser::xml::EventKind::Text &&
            e.body == "Payload #0 <ok> & " + rocket_utf8 + " A") {
            saw_rocket_text = true;
        }
    }
    CERT_CHECK(saw_comment);
    CERT_CHECK(saw_cdata);
    CERT_CHECK(saw_rocket_attr);
    CERT_CHECK(saw_rocket_text);

    // Helper for fixed-size chunk feeding via StreamReader
    auto run_fixed_chunks = [&](size_t chunk_sz) {
        flexser::xml::StreamReader reader;
        std::vector<RecordedEvent> got;
        size_t pos = 0;
        while (pos < xml.size()) {
            const size_t n = (pos + chunk_sz <= xml.size()) ? chunk_sz : (xml.size() - pos);
            auto st = reader.feed(std::string_view(xml.data() + pos, n),
                                  [&](const flexser::xml::PullEvent& ev) { record_pull_event(ev, got); });
            CERT_CHECK(st.has_value());
            pos += n;
        }
        auto fin = reader.finish([&](const flexser::xml::PullEvent& ev) { record_pull_event(ev, got); });
        CERT_CHECK(fin.has_value());
        CERT_CHECK(got == baseline);
    };

    run_fixed_chunks(1);
    run_fixed_chunks(13);
    run_fixed_chunks(4096);

    // Irregular network packet schedule mixing 1B, 13B, 4096B, and prime boundaries
    {
        static constexpr size_t kPattern[] = {1, 1, 2, 5, 13, 1, 64, 13, 257, 4096, 13, 1, 512};
        flexser::xml::StreamReader reader;
        std::vector<RecordedEvent> got;
        size_t pos = 0;
        size_t step = 0;
        while (pos < xml.size()) {
            const size_t want = kPattern[step % (sizeof(kPattern) / sizeof(kPattern[0]))];
            const size_t n = (pos + want <= xml.size()) ? want : (xml.size() - pos);
            auto st = reader.feed(std::string_view(xml.data() + pos, n),
                                  [&](const flexser::xml::PullEvent& ev) { record_pull_event(ev, got); });
            CERT_CHECK(st.has_value());
            pos += n;
            ++step;
        }
        auto fin = reader.finish([&](const flexser::xml::PullEvent& ev) { record_pull_event(ev, got); });
        CERT_CHECK(fin.has_value());
        CERT_CHECK(got == baseline);
    }

    // Error detection in PullParser (lexical unclosed tag / comment / CDATA)
    {
        flexser::xml::PullParser bad_tag("<root><item attr=\"unclosed");
        bool saw_err = false;
        while (true) {
            auto ev = bad_tag.next();
            if (ev.kind == flexser::xml::EventKind::Error) { saw_err = true; break; }
            if (ev.kind == flexser::xml::EventKind::Eof) break;
        }
        CERT_CHECK(saw_err && bad_tag.has_error());
        CERT_CHECK(bad_tag.error().code == flexser::ErrorCode::UnclosedTag);
    }

    // Error detection in StreamReader across 1-byte chunks: unclosed element & mismatched tag
    {
        const std::string_view unclosed_xml = "<root><open k='1'>hello";
        flexser::xml::StreamReader sr;
        for (char ch : unclosed_xml) {
            auto st = sr.feed(std::string_view(&ch, 1), [](const flexser::xml::PullEvent&) {});
            CERT_CHECK(st.has_value());
        }
        auto fin = sr.finish([](const flexser::xml::PullEvent&) {});
        CERT_CHECK(!fin.has_value());
        CERT_CHECK(fin.error().code == flexser::ErrorCode::UnclosedTag);
    }
    {
        const std::string_view mismatch_xml = "\xEF\xBB\xBF<root><alpha>data</beta></root>";
        flexser::xml::StreamReader sr;
        flexser::Error captured{flexser::ErrorCode::Ok, 0, {}};
        for (size_t i = 0; i < mismatch_xml.size(); i += 13) {
            const size_t n = (i + 13 <= mismatch_xml.size()) ? 13 : (mismatch_xml.size() - i);
            auto st = sr.feed(mismatch_xml.substr(i, n), [](const flexser::xml::PullEvent&) {});
            if (!st) { captured = st.error(); break; }
        }
        if (captured.code == flexser::ErrorCode::Ok) {
            auto fin = sr.finish([](const flexser::xml::PullEvent&) {});
            if (!fin) captured = fin.error();
        }
        CERT_CHECK(captured.code == flexser::ErrorCode::MismatchedClosingTag);
    }
}

// ============================================================================
// Scenario 2: DOM Null-Object Chained Navigation & CompiledXPath
// ============================================================================
void test_scenario_2_dom_and_xpath() {
    constexpr std::string_view kCatalogXml = R"xml(
<catalog xmlns:ops="urn:flexser:ops" rev="9">
  <a><present><b_val>100</b_val></present></a>
  <department code="core">
    <ops:service id="svc-1" tier="critical" tags="simd,avx512" active="true" ratio="0.875">Flexser SIMD Engine</ops:service>
    <service id="svc-2" tier="standard" tags="scalar,fallback" active="false" ratio="0.125">Legacy Adapter</service>
    <service id="svc-3" tier="critical" tags="simd,rvv" active="true" ratio="0.950">Flexser RVV Kernel &amp; Rocket &#x1F680;</service>
  </department>
  <department code="edge">
    <service id="svc-4" tier="critical" tags="stream,chunked" active="true">Stream Gateway</service>
  </department>
</catalog>
)xml";

    auto parsed = flexser::xml::parse(kCatalogXml);
    CERT_CHECK(parsed.has_value());
    flexser::Document& doc = *parsed;

    // Null-object deep chained navigation & out-of-bounds array indexing without null checks
    CERT_CHECK(doc["a"]["missing"]["b"].as<int>(42) == 42);
    CERT_CHECK(doc["a"]["present"]["b_val"].as<int>(42) == 100);
    CERT_CHECK(doc["department"]["service"][99]["deep"]["leaf"].as<int>(-7) == -7);
    CERT_CHECK(doc[999]["missing"][0].as_str("safe_default") == "safe_default");
    CERT_CHECK(!doc["a"]["missing"]["b"]);
    CERT_CHECK(doc["a"]["missing"]["b"].empty());
    CERT_CHECK(doc["a"]["missing"]["b"].size() == 0);
    CERT_CHECK(doc["a"]["missing"].attr<int>("none", 77) == 77);

    // JSON array out-of-bounds null-object chaining
    auto jdoc = flexser::json::parse(R"({"a":{"items":[10,20,30]}})");
    CERT_CHECK(jdoc.has_value());
    CERT_CHECK((*jdoc)["a"]["items"][1].as<int>(-1) == 20);
    CERT_CHECK((*jdoc)["a"]["items"][50]["nested"].as<int>(42) == 42);
    CERT_CHECK((*jdoc)["a"]["missing"]["b"].as<int>(42) == 42);

    // Attribute iteration, namespace prefix/local_name, and scalar conversions
    flexser::Node root = doc.root();
    CERT_CHECK(root.name() == "catalog");
    CERT_CHECK(root.attr<int>("rev", 0) == 9);
    size_t root_attr_count = 0;
    for (flexser::Attribute a : root.attributes()) {
        ++root_attr_count;
        if (a.prefix() == "xmlns") {
            CERT_CHECK(a.local_name() == "ops");
            CERT_CHECK(a.value() == "urn:flexser:ops");
        }
    }
    CERT_CHECK(root_attr_count == 2);

    flexser::Node first_svc = doc["department"]["ops:service"];
    CERT_CHECK(static_cast<bool>(first_svc));
    CERT_CHECK(first_svc.prefix() == "ops");
    CERT_CHECK(first_svc.local_name() == "service");
    CERT_CHECK(first_svc.attr("active").as<bool>(false) == true);
    CERT_CHECK(approx_eq(first_svc.attr("ratio").as<double>(0.0), 0.875));
    CERT_CHECK(first_svc.try_attr<int>("ratio") == std::nullopt);
    CERT_CHECK(root.is_ancestor_of(first_svc));
    CERT_CHECK(first_svc.parent().name() == "department");

    // CompiledXPath queries (paths, attribute predicates, contains, starts-with, count)
    auto run_xpath_assertions = [&](const flexser::Document& target_doc) {
        auto q_path = flexser::xml::CompiledXPath::compile("/catalog/department/service");
        CERT_CHECK(q_path.has_value());
        auto hits_path = q_path->eval(target_doc);
        CERT_CHECK(hits_path.size() == 3); // 3 unprefixed <service>, 1 <ops:service>

        auto q_pred = flexser::xml::CompiledXPath::compile("//service[@tier='critical']");
        CERT_CHECK(q_pred.has_value());
        auto hits_pred = q_pred->eval(target_doc);
        CERT_CHECK(hits_pred.size() == 2);
        CERT_CHECK(hits_pred[0].node.attr("id").value() == "svc-3");
        CERT_CHECK(hits_pred[1].node.attr("id").value() == "svc-4");

        auto q_contains_txt = flexser::xml::CompiledXPath::compile("//service[contains(., 'Rocket')]");
        CERT_CHECK(q_contains_txt.has_value());
        auto hits_ct = q_contains_txt->eval(target_doc);
        CERT_CHECK(hits_ct.size() == 1);
        CERT_CHECK(hits_ct[0].node.attr("id").value() == "svc-3");

        auto q_contains_attr = flexser::xml::CompiledXPath::compile("//*[@tier='critical'][contains(@tags, 'simd')]");
        CERT_CHECK(q_contains_attr.has_value());
        auto hits_ca = q_contains_attr->eval(target_doc);
        CERT_CHECK(hits_ca.size() == 2); // svc-1 and svc-3

        auto q_count = flexser::xml::CompiledXPath::compile("count(//service[@active='true'])");
        CERT_CHECK(q_count.has_value());
        CERT_CHECK(q_count->is_count_query());
        CERT_CHECK(q_count->eval_count(target_doc) == 2);

        auto direct_cnt = flexser::xml::xpath_count(target_doc, "//department[@code='core']/*");
        CERT_CHECK(direct_cnt.has_value() && *direct_cnt == 3);
    };

    run_xpath_assertions(doc);
    doc.build_name_index();
    CERT_CHECK(doc.has_name_index());
    run_xpath_assertions(doc);
}

// ============================================================================
// Scenario 3: Zero-Macro C++20 Struct Serde & Zero-Copy Lifecycle
// ============================================================================
struct EndpointView {
    flexser::Attr<std::string_view> protocol{};
    flexser::Text<std::string_view> uri{};
};

struct RouteZeroCopy {
    flexser::Attr<std::string_view> name{};
    flexser::Rename<"max-retries", int> max_retries = 3;
    int timeout_ms = 1500;
    std::optional<std::string_view> fallback_pool{};
    EndpointView target{};
};

struct GatewayZeroCopy {
    flexser::Attr<std::string_view> version{};
    std::vector<RouteZeroCopy> routes{};
};

struct EndpointOwned {
    flexser::Attr<std::string> protocol{};
    flexser::Text<std::string> uri{};
    bool operator==(const EndpointOwned&) const = default;
};

struct MeshServiceConfig {
    flexser::Attr<std::string> service_id{};
    flexser::Rename<"max-retries", int> max_retries = 4;
    int timeout_ms = 2500;
    bool enable_mtls = true;
    std::optional<std::string> region{};
    EndpointOwned endpoint{};
    std::vector<std::string> tags{};
    std::map<std::string, int> quotas{};
    bool operator==(const MeshServiceConfig&) const = default;
};

struct FlatEnvConfig {
    std::string app_name = "flexser";
    flexser::Rename<"http_port", int> http_port = 8080;
    double trace_ratio = 0.25;
    bool debug_mode = false;
    bool operator==(const FlatEnvConfig&) const = default;
};

struct SectionedIniConfig {
    std::string profile = "prod";
    int workers = 4;
    FlatEnvConfig gateway{};
    bool operator==(const SectionedIniConfig&) const = default;
};

void test_scenario_3_serde_and_roundtrip() {
    // 1. True Zero-Copy `from_doc<T>` with pointer-in-buffer verification
    const std::string raw_zc_xml =
        "<gateway version=\"v2.1\">"
        "<route name=\"payments\" max-retries=\"5\">"
        "<fallback_pool> standby-west </fallback_pool>"
        "<target protocol=\"grpc\">10.0.1.25:9090</target>"
        "</route>"
        "<route name=\"search\">"
        "<timeout_ms>400</timeout_ms>"
        "<target protocol=\"http2\">10.0.2.10:8080</target>"
        "</route>"
        "</gateway>";

    auto zc_doc = flexser::xml::parse(std::string_view{raw_zc_xml});
    CERT_CHECK(zc_doc.has_value());
    auto zc_res = flexser::from_doc<GatewayZeroCopy>(*zc_doc);
    CERT_CHECK(zc_res.has_value());

    const char* buf_begin = raw_zc_xml.data();
    const char* buf_end = raw_zc_xml.data() + raw_zc_xml.size();
    auto in_source_buffer = [&](std::string_view sv) {
        return !sv.empty() && sv.data() >= buf_begin && (sv.data() + sv.size()) <= buf_end;
    };

    CERT_CHECK(zc_res->version.get() == "v2.1");
    CERT_CHECK(in_source_buffer(zc_res->version.get()));
    CERT_CHECK(zc_res->routes.size() == 2);

    CERT_CHECK(zc_res->routes[0].name.get() == "payments");
    CERT_CHECK(in_source_buffer(zc_res->routes[0].name.get()));
    CERT_CHECK(zc_res->routes[0].max_retries.get() == 5);
    CERT_CHECK(zc_res->routes[0].timeout_ms == 1500); // default preserved!
    CERT_CHECK(zc_res->routes[0].fallback_pool.has_value());
    CERT_CHECK(in_source_buffer(*zc_res->routes[0].fallback_pool));
    CERT_CHECK(zc_res->routes[0].target.protocol.get() == "grpc");
    CERT_CHECK(zc_res->routes[0].target.uri.get() == "10.0.1.25:9090");
    CERT_CHECK(in_source_buffer(zc_res->routes[0].target.protocol.get()));
    CERT_CHECK(in_source_buffer(zc_res->routes[0].target.uri.get()));

    CERT_CHECK(zc_res->routes[1].name.get() == "search");
    CERT_CHECK(zc_res->routes[1].max_retries.get() == 3); // default preserved!
    CERT_CHECK(zc_res->routes[1].timeout_ms == 400);
    CERT_CHECK(!zc_res->routes[1].fallback_pool.has_value());

    // 2. Owning `from_xml<T>` & `from_json<T>` after destroying temporary input memory
    MeshServiceConfig from_transient_xml{};
    {
        std::string tmp_xml =
            "<service service_id=\"billing-core\">"
            "<max-retries>7</max-retries>"
            "<enable_mtls>true</enable_mtls>"
            "<endpoint protocol=\"https\">https://billing.internal:8443</endpoint>"
            "<tag>pci</tag><tag>tier0</tag>"
            "<quotas><read_qps>5000</read_qps><write_qps>1200</write_qps></quotas>"
            "</service>";
        auto r = flexser::from_xml<MeshServiceConfig>(tmp_xml);
        CERT_CHECK(r.has_value());
        std::memset(tmp_xml.data(), 'X', tmp_xml.size());
        from_transient_xml = std::move(*r);
    }
    CERT_CHECK(from_transient_xml.service_id.get() == "billing-core");
    CERT_CHECK(from_transient_xml.max_retries.get() == 7);
    CERT_CHECK(from_transient_xml.timeout_ms == 2500); // default preserved when omitted
    CERT_CHECK(!from_transient_xml.region.has_value());
    CERT_CHECK(from_transient_xml.endpoint.protocol.get() == "https");
    CERT_CHECK(from_transient_xml.endpoint.uri.get() == "https://billing.internal:8443");
    CERT_CHECK((from_transient_xml.tags == std::vector<std::string>{"pci", "tier0"}));
    CERT_CHECK(from_transient_xml.quotas.at("read_qps") == 5000);
    CERT_CHECK(from_transient_xml.quotas.at("write_qps") == 1200);

    // Populate optional field too and verify round-trips across formats
    MeshServiceConfig full_cfg = from_transient_xml;
    full_cfg.region = "us-central-1";
    full_cfg.timeout_ms = 900;

    // XML round-trip (preserves Attr, Text, Rename, optional, vector, map)
    const std::string xml_wire = flexser::to_xml(full_cfg, "MeshServiceConfig");
    auto rt_xml = flexser::from_xml<MeshServiceConfig>(xml_wire);
    CERT_CHECK(rt_xml.has_value());
    CERT_CHECK(*rt_xml == full_cfg);

    // Cross-format nested struct round-trip (Attr, Rename, optional, vector, map, nested struct)
    // Note: flexser::Text<T> is an XML character-data annotation; non-XML formats bind normal fields/Attr<T>.
    struct UpstreamPool {
        flexser::Attr<std::string> protocol{};
        std::string address{};
        bool operator==(const UpstreamPool&) const = default;
    };
    struct CrossFormatCluster {
        flexser::Attr<std::string> service_id{};
        flexser::Rename<"max-retries", int> max_retries = 4;
        int timeout_ms = 2500;
        bool enable_mtls = true;
        std::optional<std::string> region{};
        UpstreamPool upstream{};
        std::vector<std::string> tags{};
        std::map<std::string, int> quotas{};
        bool operator==(const CrossFormatCluster&) const = default;
    };
    CrossFormatCluster xfmt{};
    xfmt.service_id = std::string("billing-core");
    xfmt.max_retries = 7;
    xfmt.timeout_ms = 900;
    xfmt.enable_mtls = true;
    xfmt.region = "us-central-1";
    xfmt.upstream = UpstreamPool{std::string("https"), "https://billing.internal:8443"};
    xfmt.tags = {"pci", "tier0"};
    xfmt.quotas = {{"read_qps", 5000}, {"write_qps", 1200}};

    const std::string x_xml = flexser::to_xml(xfmt, "Cluster");
    auto rx_xml = flexser::from_xml<CrossFormatCluster>(x_xml);
    CERT_CHECK(rx_xml.has_value() && *rx_xml == xfmt);

    const std::string json_wire = flexser::to_json(xfmt);
    auto rt_json = flexser::from_json<CrossFormatCluster>(json_wire);
    CERT_CHECK(rt_json.has_value() && *rt_json == xfmt);

    const std::string toml_wire = flexser::to_toml(xfmt);
    auto rt_toml = flexser::from_toml<CrossFormatCluster>(toml_wire);
    CERT_CHECK(rt_toml.has_value() && *rt_toml == xfmt);

    const std::string yaml_wire = flexser::to_yaml(xfmt);
    auto rt_yaml = flexser::from_yaml<CrossFormatCluster>(yaml_wire);
    CERT_CHECK(rt_yaml.has_value() && *rt_yaml == xfmt);

    // INI round-trip (sectioned scalar config)
    SectionedIniConfig ini_orig{};
    ini_orig.profile = "staging";
    ini_orig.workers = 16;
    ini_orig.gateway.app_name = "edge-proxy";
    ini_orig.gateway.http_port = 9443;
    ini_orig.gateway.trace_ratio = 0.5;
    ini_orig.gateway.debug_mode = true;
    const std::string ini_wire = flexser::to_ini(ini_orig);
    auto rt_ini = flexser::from_ini<SectionedIniConfig>(ini_wire);
    CERT_CHECK(rt_ini.has_value());
    CERT_CHECK(*rt_ini == ini_orig);

    // .env round-trip (flat environment config)
    const std::string env_wire = flexser::to_env(ini_orig.gateway);
    auto rt_env = flexser::from_env<FlatEnvConfig>(env_wire);
    CERT_CHECK(rt_env.has_value());
    CERT_CHECK(*rt_env == ini_orig.gateway);
}

// ============================================================================
// Scenario 4: Unified Experience Across All 6 Formats
// ============================================================================
struct UnifiedAppConfig {
    std::string cluster{};
    flexser::Rename<"listen-port", int> listen_port = 80;
    double sample_rate = 1.0;
    bool tls_enabled = false;
    std::optional<std::string> zone{};
    int max_conns = 4096; // omitted in all 6 inputs to verify uniform default behavior

    bool operator==(const UnifiedAppConfig& o) const {
        return cluster == o.cluster &&
               listen_port == o.listen_port &&
               approx_eq(sample_rate, o.sample_rate) &&
               tls_enabled == o.tls_enabled &&
               zone == o.zone &&
               max_conns == o.max_conns;
    }
};

UnifiedAppConfig extract_via_unified_dom(const flexser::Document& doc) {
    UnifiedAppConfig out{};
    out.cluster = std::string(doc["cluster"].as_str(""));
    out.listen_port = doc["listen-port"].as<int>(-1);
    out.sample_rate = doc["sample_rate"].as<double>(-1.0);
    out.tls_enabled = doc["tls_enabled"].as<bool>(false);
    if (flexser::Node z = doc["zone"]; z && !z.is_null()) {
        out.zone = std::string(z.as_str());
    }
    out.max_conns = doc["max_conns"].as<int>(4096);
    return out;
}

void test_scenario_4_six_formats_unified() {
    constexpr std::string_view kXml = R"(
<config>
  <cluster>prod-us-south</cluster>
  <listen-port>8443</listen-port>
  <sample_rate>0.125</sample_rate>
  <tls_enabled>true</tls_enabled>
  <zone>dfw-1a</zone>
</config>
)";
    constexpr std::string_view kJson = R"({
  "cluster": "prod-us-south",
  "listen-port": 8443,
  "sample_rate": 0.125,
  "tls_enabled": true,
  "zone": "dfw-1a"
})";
    constexpr std::string_view kToml = R"(
# Unified TOML config
cluster = "prod-us-south"
listen-port = 8443
sample_rate = 0.125
tls_enabled = true
zone = "dfw-1a"
)";
    constexpr std::string_view kYaml = R"(
---
# Unified YAML config
cluster: "prod-us-south"
listen-port: 8443
sample_rate: 0.125
tls_enabled: true
zone: dfw-1a
)";
    constexpr std::string_view kIni = R"(
; Unified INI config
cluster = prod-us-south
listen-port = 8443
sample_rate = 0.125
tls_enabled = true
zone = dfw-1a
)";
    constexpr std::string_view kEnv = R"(
# Unified .env config
export cluster="prod-us-south"
listen-port=8443
sample_rate=0.125
tls_enabled=true
zone='dfw-1a'
)";

    UnifiedAppConfig expected{};
    expected.cluster = "prod-us-south";
    expected.listen_port = 8443;
    expected.sample_rate = 0.125;
    expected.tls_enabled = true;
    expected.zone = "dfw-1a";
    expected.max_conns = 4096;

    // 1. Struct Serde equivalence across all 6 formats
    auto s_xml  = flexser::from_xml<UnifiedAppConfig>(kXml);
    auto s_json = flexser::from_json<UnifiedAppConfig>(kJson);
    auto s_toml = flexser::from_toml<UnifiedAppConfig>(kToml);
    auto s_yaml = flexser::from_yaml<UnifiedAppConfig>(kYaml);
    auto s_ini  = flexser::from_ini<UnifiedAppConfig>(kIni);
    auto s_env  = flexser::from_env<UnifiedAppConfig>(kEnv);

    CERT_CHECK(s_xml.has_value()  && *s_xml  == expected);
    CERT_CHECK(s_json.has_value() && *s_json == expected);
    CERT_CHECK(s_toml.has_value() && *s_toml == expected);
    CERT_CHECK(s_yaml.has_value() && *s_yaml == expected);
    CERT_CHECK(s_ini.has_value()  && *s_ini  == expected);
    CERT_CHECK(s_env.has_value()  && *s_env  == expected);

    // 2. Unified Document / Node API equivalence across all 6 formats
    const std::pair<flexser::Format, std::string_view> inputs[6] = {
        {flexser::Format::Xml,  kXml},
        {flexser::Format::Json, kJson},
        {flexser::Format::Toml, kToml},
        {flexser::Format::Yaml, kYaml},
        {flexser::Format::Ini,  kIni},
        {flexser::Format::Env,  kEnv},
    };
    for (const auto& [fmt, text] : inputs) {
        auto doc = flexser::parse(text, fmt);
        CERT_CHECK(doc.has_value());
        CERT_CHECK(extract_via_unified_dom(*doc) == expected);
        auto from_d = flexser::from_doc<UnifiedAppConfig>(*doc);
        CERT_CHECK(from_d.has_value() && *from_d == expected);
    }

    // Auto-detection check on XML, JSON, TOML (non-comment first line), YAML
    constexpr std::string_view kTomlNoHeaderComment = R"(cluster = "prod-us-south"
listen-port = 8443
sample_rate = 0.125
tls_enabled = true
zone = "dfw-1a"
)";
    CERT_CHECK(flexser::from_str<UnifiedAppConfig>(kXml).value_or(UnifiedAppConfig{}) == expected);
    CERT_CHECK(flexser::from_str<UnifiedAppConfig>(kJson).value_or(UnifiedAppConfig{}) == expected);
    CERT_CHECK(flexser::from_str<UnifiedAppConfig>(kTomlNoHeaderComment).value_or(UnifiedAppConfig{}) == expected);
    CERT_CHECK(flexser::from_str<UnifiedAppConfig>(kYaml).value_or(UnifiedAppConfig{}) == expected);
}

// ============================================================================
// Scenario 5: Compile-Time Dangling Rejection & SSO Rvalue Move Safety
// ============================================================================
static_assert(!std::is_constructible_v<flexser::xml::PullParser, std::string>,
              "PullParser(std::string&&) temporary must be rejected at compile time");
static_assert(!std::is_constructible_v<flexser::xml::PullParser, std::string&&>,
              "PullParser(std::string&&) rvalue reference must be rejected at compile time");
static_assert(std::is_constructible_v<flexser::xml::PullParser, std::string_view>,
              "PullParser(std::string_view) must be allowed");
static_assert(std::is_constructible_v<flexser::xml::PullParser, const std::string&>,
              "PullParser(const std::string&) lvalue must be allowed");

[[gnu::noinline]] flexser::Result<flexser::Document> make_moved_sso_xml_doc() {
    // 13-byte payload fits strictly inside SSO inline storage (<= 15B on libstdc++/libc++)
    auto res = flexser::xml::parse(std::string("<tiny k='1'/>"));
    if (!res) return res.error();
    flexser::Document hop1 = std::move(*res);
    flexser::Document hop2{};
    hop2 = std::move(hop1);
    return hop2;
}

[[gnu::noinline]] void clobber_stack_frame() {
    volatile unsigned char trash[512];
    for (size_t i = 0; i < sizeof(trash); ++i) {
        trash[i] = static_cast<unsigned char>(0xA5u ^ i);
    }
}

void test_scenario_5_lifetime_and_sso_move() {
    auto moved_res = make_moved_sso_xml_doc();
    clobber_stack_frame();
    CERT_CHECK(moved_res.has_value());

    // Force additional moves via std::vector reallocation under ASan
    std::vector<flexser::Document> bag;
    bag.reserve(1);
    bag.push_back(std::move(*moved_res));
    bag.push_back(*flexser::json::parse(std::string("{\"k\":1}")));
    bag.push_back(*flexser::toml::parse(std::string("k = 1")));
    bag.push_back(*flexser::yaml::parse(std::string("k: 1")));
    bag.push_back(*flexser::ini::parse(std::string("k = 1")));
    bag.push_back(*flexser::env::parse(std::string("k=1")));
    clobber_stack_frame();

    CERT_CHECK(bag[0].root().name() == "tiny");
    CERT_CHECK(bag[0].root().attr<int>("k", 0) == 1);
    for (size_t i = 1; i < bag.size(); ++i) {
        CERT_CHECK(bag[i]["k"].as<int>(0) == 1);
    }
}

// ============================================================================
// Scenario 6: Third-Party Format Extension via Public `flexser::DocumentBuilder`
// ============================================================================
// Compact 25-line zero-copy parser for `"sec: k=v | k2=v2\n"` custom config records:
flexser::Result<flexser::Document> parse_kvpipe(std::string_view src) {
    flexser::Document doc;
    flexser::DocumentBuilder b(doc, flexser::Format::Ini, src.data(), src.size(), 16);
    const uint32_t root = b.emit_container(flexser::NodeKind::Object, 0, 0, 0);
    auto off = [&](std::string_view s) { return static_cast<uint32_t>(s.data() - src.data()); };
    for (size_t p = 0; p < src.size();) {
        const size_t eol = std::min(src.find('\n', p), src.size());
        std::string_view ln = flexser::num::trim_ascii(src.substr(p, eol - p));
        p = eol + 1;
        if (ln.empty() || ln[0] == '#') continue;
        const size_t col = ln.find(':');
        if (col == std::string_view::npos) return flexser::Error{flexser::ErrorCode::InvalidSyntax, off(ln)};
        const auto sec = flexser::num::trim_ascii(ln.substr(0, col));
        const uint32_t s_id = b.emit_container(flexser::NodeKind::Object, root, off(sec), uint32_t(sec.size()));
        for (size_t q = col + 1; q <= ln.size();) {
            const size_t bar = std::min(ln.find('|', q), ln.size());
            const auto kv = flexser::num::trim_ascii(ln.substr(q, bar - q));
            q = bar + 1;
            const size_t eq = kv.find('=');
            if (eq == std::string_view::npos) return flexser::Error{flexser::ErrorCode::InvalidSyntax, off(kv)};
            const auto k = flexser::num::trim_ascii(kv.substr(0, eq)), v = flexser::num::trim_ascii(kv.substr(eq + 1));
            b.emit_keyed_leaf(flexser::NodeKind::String, s_id, off(k), uint32_t(k.size()), false, off(v), uint32_t(v.size()));
        }
        b.close_container(s_id);
    }
    b.close_container(root);
    b.finish();
    return doc;
}

struct CustomEngineSection {
    std::string_view codec{};
    int lanes = 1;
    flexser::Rename<"fast-math", bool> fast_math = false;
};

struct CustomPipelineConfig {
    CustomEngineSection simd{};
    CustomEngineSection io{};
};

void test_scenario_6_custom_format_builder() {
    constexpr std::string_view kCustomInput =
        "# KVPipe custom format\n"
        "simd: codec = avx512 | lanes = 64 | fast-math = true\n"
        "io:   codec = uring  | lanes = 8  | fast-math = false\n";

    auto doc = parse_kvpipe(kCustomInput);
    CERT_CHECK(doc.has_value());

    // Inherited Node navigation + Null-Object safety
    CERT_CHECK((*doc)["simd"]["codec"].as_str() == "avx512");
    CERT_CHECK((*doc)["simd"]["lanes"].as<int>(0) == 64);
    CERT_CHECK((*doc)["simd"]["missing"].as<int>(99) == 99);
    CERT_CHECK((*doc)["io"]["codec"].as_str() == "uring");

    // Inherited Zero-Macro C++20 Zero-Copy Serde (`from_doc<T>`)
    auto cfg = flexser::from_doc<CustomPipelineConfig>(*doc);
    CERT_CHECK(cfg.has_value());
    CERT_CHECK(cfg->simd.codec == "avx512");
    CERT_CHECK(cfg->simd.codec.data() >= kCustomInput.data() &&
               cfg->simd.codec.data() < kCustomInput.data() + kCustomInput.size());
    CERT_CHECK(cfg->simd.lanes == 64);
    CERT_CHECK(cfg->simd.fast_math.get() == true);
    CERT_CHECK(cfg->io.codec == "uring");
    CERT_CHECK(cfg->io.lanes == 8);
    CERT_CHECK(cfg->io.fast_math.get() == false);
}

// ============================================================================
// Scenario 7: Exception-Free Error Handling & Lazy Line/Column Location
// ============================================================================
struct StrictPortConfig {
    int port = 0;
    double weight = 1.0;
};

void test_scenario_7_errors_and_line_col() {
    // 1. XML MismatchedClosingTag on line 4, column 5
    constexpr std::string_view kBadXml =
        "<root>\n"
        "  <header ok=\"1\"/>\n"
        "  <section>\n"
        "    </wrong>\n"
        "</root>\n";
    auto rx = flexser::xml::parse(kBadXml);
    CERT_CHECK(!rx.has_value());
    CERT_CHECK(rx.error().code == flexser::ErrorCode::MismatchedClosingTag);
    const flexser::SourceLocation loc_xml = rx.error().locate(kBadXml);
    CERT_CHECK(loc_xml.line == 4);
    CERT_CHECK(loc_xml.column == 5);
    const std::string formatted = rx.error().format(kBadXml);
    CERT_CHECK(formatted.find("4:5") != std::string::npos);

    // 2. JSON InvalidSyntax on line 3, column 12
    constexpr std::string_view kBadJson =
        "{\n"
        "  \"ok\": 123,\n"
        "  \"broken\": @bad\n"
        "}\n";
    auto rj = flexser::json::parse(kBadJson);
    CERT_CHECK(!rj.has_value());
    CERT_CHECK(rj.error().code == flexser::ErrorCode::InvalidSyntax);
    const flexser::SourceLocation loc_json = rj.error().locate(kBadJson);
    CERT_CHECK(loc_json.line == 3);
    CERT_CHECK(loc_json.column == 13);

    // 3. Invalid UTF-8 detection (overlong, lone continuation, surrogate, truncated 4B)
    std::string bad_utf8_xml =
        "<doc>\n"
        "  <ok>valid中文</ok>\n"
        "  <bad>ab";
    bad_utf8_xml.push_back(static_cast<char>(0xC0)); // overlong 2-byte lead at line 3, col 10
    bad_utf8_xml.push_back(static_cast<char>(0xAF));
    bad_utf8_xml += "</bad>\n</doc>";

    auto ru_xml = flexser::xml::parse(bad_utf8_xml, flexser::xml::ParseOptions{.validate_utf8 = true});
    CERT_CHECK(!ru_xml.has_value());
    CERT_CHECK(ru_xml.error().code == flexser::ErrorCode::InvalidUtf8);
    const flexser::SourceLocation loc_u8 = ru_xml.error().locate(bad_utf8_xml);
    CERT_CHECK(loc_u8.line == 3);
    CERT_CHECK(loc_u8.column == 10);

    // Truncated 4-byte Emoji in JSON with validate_utf8 = true
    std::string bad_utf8_json = "{\"msg\":\"hi \xF0\x9F\x9A\"}";
    auto ru_json = flexser::json::parse(bad_utf8_json, flexser::json::ParseOptions{.validate_utf8 = true});
    CERT_CHECK(!ru_json.has_value());
    CERT_CHECK(ru_json.error().code == flexser::ErrorCode::InvalidUtf8);
    CERT_CHECK(ru_json.error().locate(bad_utf8_json).line == 1);
    CERT_CHECK(ru_json.error().locate(bad_utf8_json).column == 12);

    // UTF-16 surrogate 0xED 0xA0 0x80 rejected by flexser::utf8::validate
    const std::string surrogate_seq = "ok\n\xED\xA0\x80";
    size_t bad_off = 0;
    CERT_CHECK(!flexser::utf8::validate(surrogate_seq, &bad_off));
    CERT_CHECK(bad_off == 3);

    // 4. Serde TypeMismatch handling + value_or fallback under -fno-exceptions
    auto tm_xml = flexser::from_xml<StrictPortConfig>("<cfg><port>not_a_number</port><weight>1.5</weight></cfg>");
    CERT_CHECK(!tm_xml.has_value());
    CERT_CHECK(tm_xml.error().code == flexser::ErrorCode::TypeMismatch);
    const StrictPortConfig safe_cfg = tm_xml.value_or(StrictPortConfig{9000, 2.0});
    CERT_CHECK(safe_cfg.port == 9000 && approx_eq(safe_cfg.weight, 2.0));

    auto tm_json = flexser::from_json<StrictPortConfig>(R"({"port":8080,"weight":"nan_str"})");
    CERT_CHECK(!tm_json.has_value());
    CERT_CHECK(tm_json.error().code == flexser::ErrorCode::TypeMismatch);

    // Invalid XPath error code
    auto bad_xp = flexser::xml::CompiledXPath::compile("//item[@unclosed");
    CERT_CHECK(!bad_xp.has_value());
    CERT_CHECK(bad_xp.error().code == flexser::ErrorCode::InvalidXPath);
}

} // namespace

int main() {
    std::printf("[Flexser Cert] Active Google Highway SIMD target: %s\n", flexser::simd_target());
    test_scenario_1_streaming();
    std::printf("[Flexser Cert] Scenario 1 (Streaming & Arbitrary-Chunk XML) ....... PASS\n");
    test_scenario_2_dom_and_xpath();
    std::printf("[Flexser Cert] Scenario 2 (Null-Object DOM & CompiledXPath) ....... PASS\n");
    test_scenario_3_serde_and_roundtrip();
    std::printf("[Flexser Cert] Scenario 3 (Zero-Macro C++20 Serde & Round-Trip) ... PASS\n");
    test_scenario_4_six_formats_unified();
    std::printf("[Flexser Cert] Scenario 4 (6-Format Unified API Experience) ....... PASS\n");
    test_scenario_5_lifetime_and_sso_move();
    std::printf("[Flexser Cert] Scenario 5 (Compile-Time & SSO Move Safety) ........ PASS\n");
    test_scenario_6_custom_format_builder();
    std::printf("[Flexser Cert] Scenario 6 (25-Line Custom Format Builder) ......... PASS\n");
    test_scenario_7_errors_and_line_col();
    std::printf("[Flexser Cert] Scenario 7 (-fno-exceptions Result & Line/Col) ..... PASS\n");
    std::printf("[Flexser Cert] ALL 7 SCENARIOS PASSED (%d assertions verified).\n", g_checks_passed);
    return 0;
}
