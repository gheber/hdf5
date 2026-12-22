// M7.7a: test-only create and verify over the loopback CRT transport. No ref or disk store.
#include <algorithm>
#include <optional>

#include "objstore/s3_store.hpp"
#include "engine_fixture.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_transport.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using bytes_t = std::vector<std::byte>;
using fault_t = s3_ref_emulator_t::fault_t;

std::optional<put_receipt_t>
upload(m7_s3::transport_t &client, immutable_kind_t kind, const bytes_t &bytes)
{
    const auto digest = sha256(bytes);
    if (!digest || bytes.empty() || kind_prefix(kind).empty())
        return {};
    const auto        key  = std::string(kind_prefix(kind)) + "/" + format_hex64(*digest);
    const auto        path = "lineage/" + key;
    const std::string body(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const auto        put = client.ref_request("PUT", path, "*", {}, body, 4096);
    if (!put.ok || (put.status != 200 && put.status != 412) ||
        put.length != std::to_string(put.body.size()) || (put.status == 200 && !put.body.empty()))
        return {};

    // Neither a successful PUT nor a precondition failure establishes what is stored.
    const auto get    = client.request(false, path, {}, {}, bytes.size());
    const auto actual = std::as_bytes(std::span(get.body));
    if (!get.ok || get.status != 200 || get.length != std::to_string(bytes.size()) || !get.range.empty() ||
        !std::ranges::equal(actual, bytes))
        return {};
    const auto verified = sha256(actual);
    if (!verified || *verified != *digest)
        return {};
    return put_receipt_t{key, {}, actual.size(), *verified, put.status == 200};
}

sha256_t
round_trip(m7_s3::transport_t &client, immutable_kind_t kind, const bytes_t &bytes)
{
    const auto id = sha256(bytes).value();
    for (bool created : {true, false}) {
        auto receipt = upload(client, kind, bytes);
        CHECK(receipt && receipt->created == created && receipt->version.empty());
        CHECK(receipt->key == std::string(kind_prefix(kind)) + "/" + format_hex64(id));
        CHECK(receipt->size == bytes.size() && receipt->sha256 == id);
    }
    return id;
}

void
exercise()
{
    s3_ref_emulator_t server;
    server.immutable_only = true;
    server.start();
    bytes_t expected(4096, std::byte{0xa5});
    expected.front() = std::byte{0};
    sha256_t tip;
    {
        auto client = m7_s3::connect("bucket", "us-east-1", server.port);
        CHECK(client);
        const auto pack = round_trip(*client, immutable_kind_t::pack, encode_pack(12, expected).value());
        node_t     leaf;
        leaf.slots[0] = {slot_kind_t::page, pack, k_pack_header_bytes};
        commit_t commit;
        commit.root_node_id = round_trip(*client, immutable_kind_t::node, encode_node(leaf).value());
        commit.height       = 1;
        commit.branch       = "main";
        commit.op_id.fill(1);
        commit.eof = expected.size();
        tip        = round_trip(*client, immutable_kind_t::commit, encode_commit(commit).value());
    }

    s3_store_config_t config;
    config.bucket        = "bucket";
    config.region        = "us-east-1";
    config.loopback_port = server.port;
    auto    reader       = s3_store_t::open(config).value();
    bytes_t image;
    CHECK(export_commit(*reader, tip, {}, [&](auto part) -> result_t<void> {
        image.insert(image.end(), part.begin(), part.end());
        return {};
    }));
    CHECK(image == expected);
    reader.reset();
    server.stop();
    CHECK(!server.violations && !server.signed_requests && server.objects.size() == 3);
    CHECK(server.log.size() > 12);
    for (std::size_t i = 0; i < 12; i += 2) {
        const auto &put = server.log[i], &get = server.log[i + 1];
        CHECK(put.method == "PUT" && put.if_none_match == "*" && put.if_match.empty());
        CHECK(put.status == (i % 4 ? 412 : 200) && put.applied == (i % 4 == 0));
        CHECK(get.method == "GET" && get.key == put.key && get.status == 200);
    }
    std::set<std::string> fetched;
    for (std::size_t i = 12; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        CHECK(r.method == "HEAD" || r.method == "GET");
        if (r.method == "GET") {
            CHECK(r.status == (r.key.starts_with("lineage/packs/") ? 206 : 200));
            fetched.insert(r.key);
        }
    }
    CHECK(fetched.size() == 3);
}

void
failures()
{
    s3_ref_emulator_t server;
    server.immutable_only = true;
    server.start();
    auto client = m7_s3::connect("bucket", "us-east-1", server.port);
    CHECK(client);
    const auto pack    = encode_pack(12, bytes_t(4096)).value();
    const auto key     = "lineage/packs/" + sha256_hex(pack).value();
    auto       attempt = [&] { return upload(*client, immutable_kind_t::pack, pack); };
    for (auto fault : {fault_t::status_409, fault_t::status_503, fault_t::drop_before_apply,
                       fault_t::drop_reply_after_apply, fault_t::truncated_412}) {
        server.fault_next(fault);
        CHECK(!attempt());
    }
    {
        std::lock_guard guard(server.mu);
        CHECK(server.log.size() == 5 && server.log[3].applied && server.log[4].status == 412);
        server.objects.erase(key);
    }
    server.fault_next(fault_t::corrupt_after_apply);
    CHECK(!attempt()); // 200, but the stored bytes differ.
    CHECK(!attempt()); // 412 for the same corrupt object, not a repair.
    {
        std::lock_guard guard(server.mu);
        auto           &body = server.objects.at(key).body;
        CHECK(body.size() == pack.size() && body.front() != static_cast<char>(pack.front()));
        body.front() ^= 1; // Isolate the length fault from the earlier byte corruption.
        body.pop_back();
    }
    CHECK(!attempt());
    client.reset();
    server.stop();
    CHECK(!server.violations && !server.signed_requests && server.log.size() == 11);
    CHECK(server.log[5].applied && server.log[5].status == 200);
    CHECK(server.log[7].status == 412 && server.log[9].status == 412);
    CHECK(server.objects.at(key).body.size() == pack.size() - 1);
}
} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        exercise();
        failures();
    });
}
