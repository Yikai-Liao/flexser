// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/flexser.hpp>

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct TorrentFile {
    int64_t length = 0;
    std::string_view path;
    bool operator==(const TorrentFile&) const = default;
};

struct TorrentInfo {
    std::string name;
    int64_t piece_length = 0;
    std::vector<TorrentFile> files;
    std::optional<std::string> comment;
    bool operator==(const TorrentInfo&) const = default;
};

struct PacketRecord {
    uint32_t seq = 0;
    std::string_view route;
    double latency_ms = 0.0;
    bool ok = false;
    std::span<const std::byte> payload;
};

struct OwnedPacket {
    uint32_t seq = 0;
    std::string route;
    double latency_ms = 0.0;
    bool ok = false;
    std::vector<uint8_t> payload;
    std::optional<int64_t> retry_at;
    bool operator==(const OwnedPacket&) const = default;
};

struct TelemetryRow {
    uint64_t ts_ns = 0;
    int32_t node_id = 0;
    double cpu_pct = 0.0;
    bool healthy = true;
    std::string_view region;
    std::optional<int64_t> err_code;
};

struct TomlClusterNode {
    std::string_view host;
    int port = 0;
};

struct TomlCluster {
    std::map<std::string, TomlClusterNode> nodes;
};

void test_bencode_dialect() {
    TorrentInfo info{
        .name = "flexser-v2.tar.zst",
        .piece_length = 262144,
        .files = {{1048576, "include/flexser/flexser.hpp"}, {524288, "src/core/core_runtime.cpp"}},
        .comment = std::nullopt,
    };

    const std::string encoded = flexser::to_bencode(info);
    // BEP-0003: keys `files`, `name`, `piece_length` must be strictly sorted (`f` < `n` < `p`)!
    assert(encoded.starts_with("d5:filesl"));
    assert(flexser::bencode::validate(encoded).has_value());

    // Zero-copy direct deserialization
    const auto decoded = flexser::from_bencode<TorrentInfo>(std::string_view(encoded)).value();
    assert(decoded == info);
    // Verify `std::string_view` points directly inside `encoded` buffer (`0` copy!)
    assert(decoded.files[0].path.data() >= encoded.data() &&
           decoded.files[0].path.data() < encoded.data() + encoded.size());

    // Rvalue `std::string&&` MUST reject non-empty `std::string_view` (`UnbufferedEscapeInView`)!
    auto bad_rval = flexser::from_bencode<TorrentInfo>(std::string(encoded));
    assert(!bad_rval.has_value());
    assert(bad_rval.error().code == flexser::ErrorCode::UnbufferedEscapeInView);

    // DOM round-trip
    auto doc = flexser::parse(encoded, flexser::Format::Bencode).value();
    assert(doc["name"].text() == "flexser-v2.tar.zst");
    assert(doc["piece_length"].as<int64_t>() == 262144);
    assert(flexser::bencode::write_string(doc) == encoded);

    // Adversarial Bencode rejections (`-0`, leading zeros, unsorted keys, trailing bytes)
    assert(!flexser::bencode::validate("i-0e").has_value());
    assert(!flexser::bencode::validate("i03e").has_value());
    assert(!flexser::bencode::validate("03:abc").has_value());
    assert(!flexser::bencode::validate("d1:bi1e1:ai2ee").has_value());
    assert(!flexser::bencode::validate("i42eEXTRA").has_value());
}

void test_msgpack_dialect_and_transcoding() {
    OwnedPacket pkt{
        .seq = 900001u,
        .route = "hk-edge-01",
        .latency_ms = 1.875,
        .ok = true,
        .payload = {0xDEu, 0xADu, 0xBEu, 0xEFu, 0x00u, 0x42u},
        .retry_at = -123456789LL,
    };

    const std::string wire = flexser::to_msgpack(pkt);
    assert(flexser::msgpack::validate(wire).has_value());

    // Owning round-trip
    const auto back = flexser::from_msgpack<OwnedPacket>(std::string_view(wire)).value();
    assert(back == pkt);

    // Zero-copy `std::string_view` + `std::span<const std::byte>` borrow verification
    const auto view_pkt = flexser::from_msgpack<PacketRecord>(std::string_view(wire)).value();
    assert(view_pkt.seq == 900001u);
    assert(view_pkt.route == "hk-edge-01");
    assert(std::fabs(view_pkt.latency_ms - 1.875) < 1e-12);
    assert(view_pkt.ok == true);
    assert(view_pkt.payload.size() == 6u);
    assert(static_cast<uint8_t>(view_pkt.payload[0]) == 0xDEu);
    assert(static_cast<uint8_t>(view_pkt.payload[4]) == 0x00u);
    // Pointer identity inside `wire`!
    assert(view_pkt.route.data() >= wire.data() && view_pkt.route.data() < wire.data() + wire.size());
    assert(reinterpret_cast<const char*>(view_pkt.payload.data()) >= wire.data() &&
           reinterpret_cast<const char*>(view_pkt.payload.data()) < wire.data() + wire.size());

    // Rvalue `std::string&&` lifetime safety check on zero-copy `span<const std::byte>` / `string_view`
    auto bad_rval = flexser::from_msgpack<PacketRecord>(std::string(wire));
    assert(!bad_rval.has_value());
    assert(bad_rval.error().code == flexser::ErrorCode::UnbufferedEscapeInView);

    // Unknown nested subtree O(1) skipping + DOM inspection
    auto doc = flexser::msgpack::parse(wire).value();
    assert(doc["route"].text() == "hk-edge-01");
    assert(doc["seq"].as<uint64_t>() == 900001u);

    // Reserved 0xc1 byte & truncated payload rejection
    const std::string bad_c1("\x81\xa1k\xc1", 4);
    assert(!flexser::msgpack::validate(bad_c1).has_value());
    assert(!flexser::msgpack::validate(std::string_view(wire.data(), wire.size() - 2u)).has_value());

    // Zero-DOM L1 Streaming Transcoding (`Bencode <-> MessagePack`)
    const std::string ben = "d4:host9:127.0.0.14:porti8080e4:tagsli10ei20eee";
    const std::string mp = flexser::dialect::transcode<flexser::bencode::BencodeDialect, flexser::msgpack::MsgPackEmitter>(ben).value();
    const std::string ben_back = flexser::dialect::transcode<flexser::msgpack::MsgPackDialect, flexser::bencode::BencodeEmitter>(mp).value();
    assert(ben_back == ben);
}

void test_arrow_zero_copy_c_data_interface() {
    std::vector<TelemetryRow> rows{
        {1700000000001ULL, 10, 42.5,  true,  "ap-east-1", std::nullopt},
        {1700000000002ULL, 11, 88.25, false, "us-west-2", 503},
        {1700000000003ULL, 12, 12.0,  true,  "eu-central", std::nullopt},
        {1700000000004ULL, 13, 67.75, true,  "ap-east-1", 429},
    };

    auto quick_batch = flexser::to_arrow(rows);
    assert(quick_batch.size() == 4u);

    flexser::arrow::RecordBatch<TelemetryRow> batch;
    batch.append_rows(rows);
    assert(batch.num_rows() == 4u);

    // Capture raw buffer addresses BEFORE export to prove 100% O(1) zero-copy ownership transfer!
    const uint64_t* orig_ts_ptr = std::get<0>(batch.columns()).values_or_offsets.data();
    const char* orig_str_arena  = std::get<4>(batch.columns()).byte_data.base();

    flexser::arrow::ScopedArrowSchema schema;
    flexser::arrow::ScopedArrowArray array;
    flexser::arrow::export_to_c(std::move(batch), schema.get(), array.get());

    assert(std::string_view(schema.ref().format) == "+s");
    assert(schema.ref().n_children == 6);
    assert(array.ref().length == 4);

    auto view = flexser::arrow::import_view_from_c<TelemetryRow>(schema.ref(), array.ref()).value();
    assert(view.num_rows() == 4u);

    // Verify exact pointer identity (ZERO copy on both fixed-width numeric & UTF-8 string arena!)
    const auto ts_span = view.column_span<0>();
    assert(ts_span.data() == orig_ts_ptr);
    assert(ts_span[2] == 1700000000003ULL);
    assert(view.string_at<4>(1).data() >= orig_str_arena);
    assert(view.string_at<4>(1) == "us-west-2");
    assert(view.is_null<5>(0) == true);
    assert(view.is_null<5>(1) == false);
    assert(view.row(1).err_code == 503);

    // Test Arrow zero-copy slice offset (`array.value.offset = 1, length = 2`)
    ArrowArray sliced = array.ref();
    sliced.offset = 1;
    sliced.length = 2;
    sliced.release = [](ArrowArray* a) noexcept { a->release = nullptr; }; // non-owning slice
    std::vector<TelemetryRow> sliced_rows;
    assert(flexser::from_arrow_into(schema.ref(), sliced, sliced_rows).has_value());
    assert(sliced_rows.size() == 2u);
    assert(sliced_rows[0].node_id == 11 && sliced_rows[0].err_code == 503);
    assert(sliced_rows[1].node_id == 12 && !sliced_rows[1].err_code.has_value());
}

void test_zero_tree_toml_and_yaml_fast_paths() {
    const std::string toml_src =
        "[nodes.alpha]\nhost = \"10.0.0.1\"\nport = 8080\n"
        "[nodes.beta]\nhost = \"10.0.0.2\"\nport = 8081\n";
    const auto cluster = flexser::from_toml<TomlCluster>(std::string_view(toml_src)).value();
    assert(cluster.nodes.size() == 2u);
    assert(cluster.nodes.at("alpha").host == "10.0.0.1");
    assert(cluster.nodes.at("beta").port == 8081);
    // Verify zero-copy `string_view` inside `toml_src`!
    assert(cluster.nodes.at("alpha").host.data() >= toml_src.data() &&
           cluster.nodes.at("alpha").host.data() < toml_src.data() + toml_src.size());

    // Duplicate TOML key MUST still fail!
    const std::string dup_toml = "[nodes.alpha]\nhost = \"a\"\nhost = \"b\"\nport = 1\n";
    assert(!flexser::from_toml<TomlCluster>(dup_toml).has_value());
}

} // namespace


struct DialectItem {
    uint64_t id = 0;
    std::string name;
    double score = 0.0;
    bool active = false;
};

struct DialectItemView {
    uint64_t id = 0;
    std::string_view name;
};

struct GitCoreSec {
    bool bare = false;
    int64_t repositoryformatversion = 0;
    std::string filemode;
};

struct GitConfigModel {
    GitCoreSec core;
};

struct DebPkg {
    std::string Package;
    std::string Version;
    std::string Description;
};

static void test_unified_brace_and_config_dialects() {
    constexpr std::string_view kJson5 =
        "{\n"
        "  // line comment\n"
        "  id: 0x2A,\n"
        "  /* block comment */\n"
        "  'name': 'alpha\\x21',\n"
        "  score: .5,\n"
        "  active: true,\n"
        "}";
    auto j5_doc = flexser::json5::parse(kJson5);
    assert(j5_doc.has_value());
    assert(j5_doc->root()["id"].as<int64_t>() == 42);
    assert(j5_doc->root()["name"].text() == "alpha!");

    auto j5_typed = flexser::from_json5<DialectItem>(kJson5);
    assert(j5_typed.has_value());
    assert(j5_typed->id == 42 && j5_typed->name == "alpha!" && j5_typed->score == 0.5 && j5_typed->active);

    std::vector<DialectItem> batch = {{1, "one", 1.5, true}, {2, "two", 2.5, false}};
    std::string j5_out = flexser::to_json5(batch);
    auto j5_rt = flexser::from_json5<std::vector<DialectItem>>(j5_out);
    assert(j5_rt.has_value() && j5_rt->size() == 2 && (*j5_rt)[1].name == "two");

    auto j5_dangling = flexser::from_json5<DialectItemView>(std::string("{id:1,name:\"temp\"}"));
    assert(!j5_dangling.has_value() && j5_dangling.error().code == flexser::ErrorCode::UnbufferedEscapeInView);
    assert(!flexser::json5::validate("{id: 1 /* unclosed").has_value());

    constexpr std::string_view kHjson =
        "# service manifest\n"
        "id: 7\n"
        "name: hello hjson world\n"
        "score: 3.25\n"
        "active: true\n";
    auto hj_typed = flexser::from_hjson<DialectItem>(kHjson);
    assert(hj_typed.has_value());
    assert(hj_typed->id == 7 && hj_typed->name == "hello hjson world" && hj_typed->score == 3.25 && hj_typed->active);

    constexpr std::string_view kHjsonMulti = "{\n  note:\n    '''\n    line one\n    line two\n    '''\n}\n";
    auto hj_doc = flexser::hjson::parse(kHjsonMulti);
    assert(hj_doc.has_value());
    assert(hj_doc->root()["note"].text() == "line one\nline two");
    std::string hj_as_json = flexser::json::write_string(*hj_doc);
    assert(flexser::json::validate(hj_as_json).has_value());
    assert(!flexser::hjson::validate("[ 1,, 2 ]").has_value());

    std::string csv_out = flexser::to_csv(batch);
    auto csv_rt = flexser::from_csv<std::vector<DialectItem>>(csv_out);
    assert(csv_rt.has_value() && csv_rt->size() == 2 && (*csv_rt)[0].name == "one" && (*csv_rt)[1].id == 2);
    auto csv_quoted = flexser::from_csv<std::vector<DialectItem>>("id,name,score,active\n9,\"a,\"\"b\"\"\",4.5,true\n");
    assert(csv_quoted.has_value() && csv_quoted->size() == 1 && (*csv_quoted)[0].name == "a,\"b\"");
    auto csv_dangling = flexser::from_csv<std::vector<DialectItemView>>(std::string("id,name\n1,ephemeral\n"));
    assert(!csv_dangling.has_value() && csv_dangling.error().code == flexser::ErrorCode::UnbufferedEscapeInView);
    assert(!flexser::csv::validate("id,name\n1,\"unclosed\n").has_value());

    constexpr std::string_view kProps =
        "# comment\n"
        "id = 99\n"
        "name : cafe\\nlatte\\\n"
        "    _warm\n"
        "score = 8.5\n"
        "active = true\n";
    auto prop_typed = flexser::from_properties<DialectItem>(kProps);
    assert(prop_typed.has_value());
    assert(prop_typed->id == 99 && prop_typed->name == "cafe\nlatte_warm" && prop_typed->active);
    std::string prop_out = flexser::to_properties(*prop_typed);
    auto prop_rt = flexser::from_properties<DialectItem>(prop_out);
    assert(prop_rt.has_value() && prop_rt->name == "cafe\nlatte_warm");
    assert(!flexser::properties::validate("bad=\\u12G4").has_value());

    constexpr std::string_view kGitCfg =
        "[Core]\n"
        "  bare\n"
        "  filemode = true\n"
        "[remote \"origin\"]\n"
        "  url = \"https://example.com/repo.git\"\n"
        "[core]\n"
        "  repositoryformatversion = 1\n";
    auto gc_typed = flexser::from_gitconfig<GitConfigModel>(kGitCfg);
    assert(gc_typed.has_value());
    assert(gc_typed->core.bare && gc_typed->core.repositoryformatversion == 1 && gc_typed->core.filemode == "true");
    auto gc_doc = flexser::gitconfig::parse(kGitCfg);
    assert(gc_doc.has_value());
    assert(gc_doc->root()["core"]["repositoryformatversion"].as<int64_t>() == 1);
    assert(gc_doc->root()["remote.origin"]["url"].text() == "https://example.com/repo.git");
    assert(!flexser::gitconfig::validate("orphan = 1\n").has_value());

    constexpr std::string_view kDeb =
        "Package: flexser\n"
        "Version: 1.0.0\n"
        "Description: fast serde\n"
        " second folded line\n"
        "\n"
        "Package: highway\n"
        "Version: 1.2.0\n"
        "Description: simd\n";
    auto deb_pkgs = flexser::from_deb822<std::vector<DebPkg>>(kDeb);
    assert(deb_pkgs.has_value() && deb_pkgs->size() == 2);
    assert((*deb_pkgs)[0].Package == "flexser");
    assert((*deb_pkgs)[0].Description == "fast serde\n second folded line");
    std::string deb_out = flexser::to_deb822(*deb_pkgs);
    auto deb_rt = flexser::from_deb822<std::vector<DebPkg>>(deb_out);
    assert(deb_rt.has_value() && deb_rt->size() == 2 && (*deb_rt)[1].Package == "highway");
    assert(!flexser::deb822::validate(" orphaned_continuation\n").has_value());
}

struct UnifiedSubCfg {
    std::string host;
    int64_t port = 0;
    bool tls = false;
};

struct UnifiedAppCfg {
    UnifiedSubCfg primary;
    std::vector<UnifiedSubCfg> replicas;
};

void test_frame_codec_unified_fast_paths() {
    // 1. Bencode PreFormattedKeys (DecimalColon) fast struct & sequence roundtrip
    std::vector<DialectItem> items = {
        {7, "alpha", 12.5, true},
        {8, "beta", -3.25, false},
    };
    const std::string benc = flexser::to_bencode(items);
    auto benc_rt = flexser::from_bencode<std::vector<DialectItem>>(benc);
    assert(benc_rt.has_value() && benc_rt->size() == 2);
    assert((*benc_rt)[0].id == 7 && (*benc_rt)[0].name == "alpha" && (*benc_rt)[0].active);
    assert((*benc_rt)[1].id == 8 && (*benc_rt)[1].name == "beta" && !(*benc_rt)[1].active);

    // 2. CSV header-compiled column permutation + reuse with omitted columns
    constexpr std::string_view kPermCsv =
        "active,name,extra_col,id,score\ntrue,perm_one,ignored,42,9.5\nfalse,\"quoted,\"\"two\"\"\",skip,43,1.25\n";
    std::vector<DialectItem> csv_rows = {{999, "stale", 99.0, false}};
    assert(flexser::csv::read_direct_into(kPermCsv, csv_rows).has_value());
    assert(csv_rows.size() == 2);
    assert(csv_rows[0].id == 42 && csv_rows[0].name == "perm_one" && csv_rows[0].active && csv_rows[0].score == 9.5);
    assert(csv_rows[1].id == 43 && csv_rows[1].name == "quoted,\"two\"" && !csv_rows[1].active);

    // 3. Generalized zero-staging TOML (flat struct, [section] + [[aot]], zero-alloc writer, >8B map reuse)
    const UnifiedSubCfg flat_in{"db.internal", 5432, true};
    const std::string flat_toml = flexser::to_toml(flat_in);
    auto flat_toml_rt = flexser::from_toml<UnifiedSubCfg>(flat_toml);
    assert(flat_toml_rt.has_value() && flat_toml_rt->host == "db.internal" && flat_toml_rt->port == 5432 && flat_toml_rt->tls);

    const UnifiedAppCfg app_in{{"leader.local", 6379, true}, {{"r1.local", 6380, false}, {"r2.local", 6381, true}}};
    const std::string app_toml = flexser::to_toml(app_in);
    auto app_toml_rt = flexser::from_toml<UnifiedAppCfg>(app_toml);
    assert(app_toml_rt.has_value() && app_toml_rt->primary.host == "leader.local" && app_toml_rt->replicas.size() == 2);
    assert(app_toml_rt->replicas[1].host == "r2.local" && app_toml_rt->replicas[1].port == 6381 && app_toml_rt->replicas[1].tls);

    // 4. Generalized zero-DOM YAML (flat struct, root sequence, nested block struct + sequence)
    const std::string flat_yaml = flexser::to_yaml(flat_in);
    auto flat_yaml_rt = flexser::from_yaml<UnifiedSubCfg>(flat_yaml);
    assert(flat_yaml_rt.has_value() && flat_yaml_rt->host == "db.internal" && flat_yaml_rt->port == 5432 && flat_yaml_rt->tls);

    const std::string seq_yaml = flexser::to_yaml(app_in.replicas);
    auto seq_yaml_rt = flexser::from_yaml<std::vector<UnifiedSubCfg>>(seq_yaml);
    assert(seq_yaml_rt.has_value() && seq_yaml_rt->size() == 2 && (*seq_yaml_rt)[0].host == "r1.local");

    const std::string app_yaml = flexser::to_yaml(app_in);
    auto app_yaml_rt = flexser::from_yaml<UnifiedAppCfg>(app_yaml);
    assert(app_yaml_rt.has_value() && app_yaml_rt->primary.port == 6379 && app_yaml_rt->replicas.size() == 2);

    // 5. >8-byte map key reuse with shared 8-byte prefix + wire-order prediction tape
    struct LongKeyMapDoc { std::map<std::string, UnifiedSubCfg> endpoints; };
    constexpr std::string_view kLongMapToml1 =
        "[endpoints.service_node_alpha]\nhost = \"a\"\nport = 1\ntls = true\n"
        "[endpoints.service_node_beta]\nhost = \"b\"\nport = 2\ntls = false\n";
    constexpr std::string_view kLongMapToml2 =
        "[endpoints.service_node_alpha]\nhost = \"a2\"\nport = 10\ntls = false\n"
        "[endpoints.service_node_beta]\nhost = \"b2\"\nport = 20\ntls = true\n";
    LongKeyMapDoc ldoc{};
    assert(flexser::toml::read_direct_into(kLongMapToml1, ldoc).has_value());
    assert(ldoc.endpoints.size() == 2 && ldoc.endpoints["service_node_beta"].port == 2);
    assert(flexser::toml::read_direct_into(kLongMapToml2, ldoc).has_value());
    assert(ldoc.endpoints.size() == 2 && ldoc.endpoints["service_node_alpha"].host == "a2" && ldoc.endpoints["service_node_beta"].port == 20);
}

int main() {
    test_frame_codec_unified_fast_paths();
    test_unified_brace_and_config_dialects();
    test_bencode_dialect();
    test_msgpack_dialect_and_transcoding();
    test_arrow_zero_copy_c_data_interface();
    test_zero_tree_toml_and_yaml_fast_paths();
    std::cout << "All dialect, binary (MessagePack), and columnar (Apache Arrow C ABI) tests passed!\n";
    return 0;
}
