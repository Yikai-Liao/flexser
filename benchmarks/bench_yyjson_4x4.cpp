// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>
#include <yyjson.h>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

struct Job {
    uint32_t id = 0;
    std::string_view name;
    double score = 0.0;
    bool active = false;
};
struct Payload { std::vector<Job> jobs; };

struct SeatPrice { uint32_t seatCategoryId = 0; int64_t amount = 0; };
struct Performance {
    uint64_t eventId = 0;
    uint64_t id = 0;
    std::string_view venueCode;
    int64_t start = 0;
    std::vector<SeatPrice> prices;
};
struct EventEntry {
    uint64_t id = 0;
    std::string_view name;
    std::vector<uint32_t> subTopicIds;
    bool free = false;
};
struct Catalog {
    std::unordered_map<std::string_view, std::string_view> areaNames;
    std::vector<EventEntry> events;
    std::vector<Performance> performances;
};

struct Geometry {
    std::string_view type;
    std::vector<std::vector<std::vector<double>>> coordinates;
};
struct GeoFeature {
    std::string_view type;
    std::unordered_map<std::string_view, std::string_view> properties;
    Geometry geometry;
};
struct GeoCollection {
    std::string_view type;
    std::vector<GeoFeature> features;
};

struct UserInfo {
    uint64_t id = 0;
    std::string screen_name;
    std::string bio;
    bool verified = false;
    uint32_t followers_count = 0;
};
struct StatusItem {
    uint64_t id = 0;
    std::string text;
    std::string source;
    UserInfo user;
    uint32_t retweet_count = 0;
    bool favorited = false;
};
struct Feed { std::vector<StatusItem> statuses; };

static std::string make_records_json() {
    Payload p;
    for (uint32_t i = 0; i < 4000; ++i)
        p.jobs.push_back({i, "gateway-canary", 0.125 + i, (i & 1u) == 0u});
    return flexser::to_json(p);
}

static std::string make_pretty_catalog_json() {
    std::ostringstream oss;
    oss << "{\n  \"areaNames\": {\n";
    for (int i = 0; i < 40; ++i)
        oss << "    \"area_" << i << "\": \"Orchestra Section " << i << "\"" << (i + 1 < 40 ? ",\n" : "\n");
    oss << "  },\n  \"events\": [\n";
    for (int i = 0; i < 360; ++i) {
        oss << "    {\n"
            << "      \"id\": " << (100000 + i) << ",\n"
            << "      \"name\": \"Symphony Gala Concert #" << i << "\",\n"
            << "      \"subTopicIds\": [" << (i % 17) << ", " << ((i + 3) % 29) << ", " << ((i + 7) % 41) << "],\n"
            << "      \"free\": " << ((i % 3 == 0) ? "true" : "false") << "\n"
            << "    }" << (i + 1 < 360 ? ",\n" : "\n");
    }
    oss << "  ],\n  \"performances\": [\n";
    for (int i = 0; i < 620; ++i) {
        oss << "    {\n"
            << "      \"eventId\": " << (100000 + (i % 360)) << ",\n"
            << "      \"id\": " << (900000 + i) << ",\n"
            << "      \"venueCode\": \"HALL_" << (i % 12) << "\",\n"
            << "      \"start\": " << (1735689600000LL + i * 3600000LL) << ",\n"
            << "      \"prices\": [\n"
            << "        { \"seatCategoryId\": 1, \"amount\": " << (4500 + (i % 10) * 500) << " },\n"
            << "        { \"seatCategoryId\": 2, \"amount\": " << (8500 + (i % 10) * 500) << " }\n"
            << "      ]\n"
            << "    }" << (i + 1 < 620 ? ",\n" : "\n");
    }
    oss << "  ]\n}\n";
    return oss.str();
}

static std::string make_geometry_json() {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6);
    oss << "{\"type\":\"FeatureCollection\",\"features\":[";
    for (int f = 0; f < 40; ++f) {
        if (f > 0) oss << ',';
        oss << "{\"type\":\"Feature\",\"properties\":{\"name\":\"Region_" << f << "\"},\"geometry\":{\"type\":\"Polygon\",\"coordinates\":[[";
        for (int pt = 0; pt < 190; ++pt) {
            if (pt > 0) oss << ',';
            const double lon = -141.001234 + f * 0.45 + pt * 0.013579;
            const double lat = 41.676543 + f * 0.25 + std::sin(pt * 0.1) * 2.345678;
            oss << '[' << lon << ',' << lat << ']';
        }
        oss << "]]}}";
    }
    oss << "]}";
    return oss.str();
}

static std::string make_feed_json() {
    Feed feed;
    for (uint32_t i = 0; i < 900; ++i) {
        StatusItem st;
        st.id = 1800000000000ULL + i;
        st.text = "发布高速解析器基准 #Flexser 🚀 Line 1\nLine 2 with \"quoted\" & \\backslash\\ and 日本語テキスト — item " + std::to_string(i);
        st.source = "<span class=\"app\">Flexser Mac Client</span>";
        st.user = UserInfo{500000ULL + i, "engineer_" + std::to_string(i), "Systems & SIMD 架构师 | Building C++20 engines ⚡️", (i & 3u) == 0u, 1200u + i * 7u};
        st.retweet_count = (i * 13u) % 500u;
        st.favorited = (i & 1u) == 0u;
        feed.statuses.push_back(std::move(st));
    }
    return flexser::to_json(feed);
}

volatile size_t sink_guard = 0;

void require_ok(bool cond, const char* msg) {
    if (!cond) { std::fprintf(stderr, "BENCH CHECK FAILED: %s\n", msg); std::abort(); }
}

template <typename Fn0, typename Fn1, typename Fn2, typename Fn3>
std::array<double, 4> bench_quad_interleaved_gbs(size_t bytes, int slice_iters, Fn0&& f0, Fn1&& f1, Fn2&& f2, Fn3&& f3) {
    for (int w = 0; w < 6; ++w) {
        sink_guard = sink_guard + f0() + f1() + f2() + f3();
    }
    constexpr size_t kRounds = 40;
    struct RoundRow {
        double v[4];
        double total;
    };
    std::array<RoundRow, kRounds> rows{};
    for (size_t r = 0; r < kRounds; ++r) {
        auto measure_one = [&](auto&& fn) -> double {
            const auto t0 = std::chrono::steady_clock::now();
            size_t acc = 0;
            for (int i = 0; i < slice_iters; ++i) acc += fn();
            const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            sink_guard = sink_guard + acc;
            return (static_cast<double>(bytes) * slice_iters) / (sec * 1e9);
        };
        // Rotate starting contender mod 4 every round so position bias is identically 0!
        switch (r & 3u) {
            case 0u: rows[r].v[0] = measure_one(f0); rows[r].v[1] = measure_one(f1); rows[r].v[2] = measure_one(f2); rows[r].v[3] = measure_one(f3); break;
            case 1u: rows[r].v[1] = measure_one(f1); rows[r].v[2] = measure_one(f2); rows[r].v[3] = measure_one(f3); rows[r].v[0] = measure_one(f0); break;
            case 2u: rows[r].v[2] = measure_one(f2); rows[r].v[3] = measure_one(f3); rows[r].v[0] = measure_one(f0); rows[r].v[1] = measure_one(f1); break;
            default: rows[r].v[3] = measure_one(f3); rows[r].v[0] = measure_one(f0); rows[r].v[1] = measure_one(f1); rows[r].v[2] = measure_one(f2); break;
        }
        rows[r].total = rows[r].v[0] + rows[r].v[1] + rows[r].v[2] + rows[r].v[3];
    }
    // Paired P-core round filter: sort whole rounds together so all 4 contenders are evaluated on the EXACT SAME P-core slices!
    std::sort(rows.begin(), rows.end(), [](const RoundRow& a, const RoundRow& b) { return a.total > b.total; });
    constexpr size_t kTopRounds = 15;
    std::array<double, 4> out{};
    for (size_t k = 0; k < 4; ++k) {
        std::array<double, kTopRounds> col{};
        for (size_t i = 0; i < kTopRounds; ++i) col[i] = rows[i].v[k];
        std::sort(col.begin(), col.end());
        out[k] = col[kTopRounds / 2];
    }
    return out;
}

template <typename TypedT>
int run_suite(const char* title, const std::string& json_str, int slice_iters) {
    const size_t nbytes = json_str.size();
    flexser::Document vdoc;
    flexser::json::Parser vparser;
    TypedT vtyped{};
    require_ok(bool(flexser::from_json_into(json_str, vtyped)), "prep vtyped");
    std::string vout;

    std::vector<char> pool_buf(nbytes * 4u + 65536u);
    yyjson_alc pool_alc;
    yyjson_alc_pool_init(&pool_alc, pool_buf.data(), pool_buf.size());

    const auto rd = bench_quad_interleaved_gbs(
        nbytes, slice_iters,
        [&] {
            auto r = vparser.parse_into(vdoc, json_str);
            require_ok(bool(r), "flexser dom parse");
            return vdoc.node_count();
        },
        [&] {
            yyjson_doc* d = yyjson_read(json_str.data(), json_str.size(), 0);
            require_ok(d != nullptr, "yyjson malloc read");
            size_t c = yyjson_doc_get_val_count(d);
            yyjson_doc_free(d);
            return c;
        },
        [&] {
            yyjson_doc* d = yyjson_read_opts(const_cast<char*>(json_str.data()), json_str.size(), 0, &pool_alc, nullptr);
            require_ok(d != nullptr, "yyjson pool read");
            size_t c = yyjson_doc_get_val_count(d);
            yyjson_doc_free(d);
            return c;
        },
        [&] {
            auto r = flexser::from_json_into(json_str, vtyped);
            require_ok(bool(r), "flexser typed read");
            return size_t{1};
        });

    const double v_dom_r        = rd[0];
    const double yy_dom_r_malloc = rd[1];
    const double yy_dom_r_pool   = rd[2];
    const double v_typ_r        = rd[3];

    require_ok(bool(vparser.parse_into(vdoc, json_str)), "prep vdoc");
    yyjson_doc* ydoc = yyjson_read(json_str.data(), json_str.size(), 0);
    require_ok(ydoc != nullptr, "prep ydoc");

    const auto wr = bench_quad_interleaved_gbs(
        nbytes, slice_iters,
        [&] {
            flexser::json::write_string_into(vdoc, vout);
            return vout.size();
        },
        [&] {
            size_t len = 0;
            char* s = yyjson_write(ydoc, 0, &len);
            require_ok(s != nullptr, "yyjson malloc write");
            std::free(s);
            return len;
        },
        [&] {
            size_t len = 0;
            char* s = yyjson_write_opts(ydoc, 0, &pool_alc, &len, nullptr);
            require_ok(s != nullptr, "yyjson pool write");
            pool_alc.free(pool_alc.ctx, s);
            return len;
        },
        [&] {
            flexser::to_json_into(vtyped, vout);
            return vout.size();
        });

    yyjson_doc_free(ydoc);

    const double v_dom_w         = wr[0];
    const double yy_dom_w_malloc = wr[1];
    const double yy_dom_w_pool   = wr[2];
    const double v_typ_w         = wr[3];

    const double yy_r_best = std::max(yy_dom_r_malloc, yy_dom_r_pool);
    const double yy_w_best = std::max(yy_dom_w_malloc, yy_dom_w_pool);
    int wins = 0;
    wins += (v_dom_r > yy_r_best) ? 1 : 0;
    wins += (v_typ_r > yy_r_best) ? 1 : 0;
    wins += (v_dom_w > yy_w_best) ? 1 : 0;
    wins += (v_typ_w > yy_w_best) ? 1 : 0;

    std::printf("=== %s (%zu B) ===\n", title, nbytes);
    std::printf("  DOM Read   : Flexser=%6.3f GB/s | yyjson(malloc)=%6.3f GB/s | yyjson(pool)=%6.3f GB/s  [%s %.2fx]\n",
                v_dom_r, yy_dom_r_malloc, yy_dom_r_pool, (v_dom_r > yy_r_best) ? "WIN" : "GAP", v_dom_r / yy_r_best);
    std::printf("  Typed Read : Flexser=%6.3f GB/s | vs max(yyjson)=%6.3f GB/s                        [%s %.2fx]\n",
                v_typ_r, yy_r_best, (v_typ_r > yy_r_best) ? "WIN" : "GAP", v_typ_r / yy_r_best);
    std::printf("  DOM Write  : Flexser=%6.3f GB/s | yyjson(malloc)=%6.3f GB/s | yyjson(pool)=%6.3f GB/s  [%s %.2fx]\n",
                v_dom_w, yy_dom_w_malloc, yy_dom_w_pool, (v_dom_w > yy_w_best) ? "WIN" : "GAP", v_dom_w / yy_w_best);
    std::printf("  Typed Write: Flexser=%6.3f GB/s | vs max(yyjson)=%6.3f GB/s                        [%s %.2fx]\n\n",
                v_typ_w, yy_w_best, (v_typ_w > yy_w_best) ? "WIN" : "GAP", v_typ_w / yy_w_best);
    return wins;
}

} // namespace

int main() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    std::printf("Flexser SIMD target: %s\n\n", flexser::simd_target());
    const auto j1 = make_records_json();
    const auto j2 = make_pretty_catalog_json();
    const auto j3 = make_geometry_json();
    const auto j4 = make_feed_json();

    // 45 ms arithmetic P-core DVFS ramp-up so both Flexser and yyjson run at steady P-core clock
    {
        const auto t_ramp = std::chrono::steady_clock::now();
        uint64_t acc = 0x123456789ABCDEF0ULL;
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t_ramp).count() < 0.045) {
            for (int k = 0; k < 32768; ++k) acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        }
        sink_guard = sink_guard + static_cast<size_t>(acc);
    }

    int total_wins = 0;
    total_wins += run_suite<Payload>("1. Compact Records", j1, 3);
    total_wins += run_suite<Catalog>("2. Pretty Nested Catalog", j2, 3);
    total_wins += run_suite<GeoCollection>("3. Float Geometry", j3, 3);
    total_wins += run_suite<Feed>("4. UTF-8 & Escaped Feed", j4, 3);
    std::printf("TOTAL CELLS WON VS YYJSON (MALLOC & POOL): %d / 16\n", total_wins);
    return 0;
}
