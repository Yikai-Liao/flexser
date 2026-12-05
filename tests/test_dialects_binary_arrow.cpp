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

int main() {
    test_bencode_dialect();
    test_msgpack_dialect_and_transcoding();
    test_arrow_zero_copy_c_data_interface();
    test_zero_tree_toml_and_yaml_fast_paths();
    std::cout << "All dialect, binary (MessagePack), and columnar (Apache Arrow C ABI) tests passed!\n";
    return 0;
}
