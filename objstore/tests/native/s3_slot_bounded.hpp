#pragma once

// Whole node and commit reads on an admitted loopback slot client are one bounded GET, with no
// sizing HEAD. Packs, the separate M7 reader and every failure keep their established behavior.
#include <chrono>
#include <string>

namespace slot_bounded {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;
using access_t = m7_s3::slot_access_t;
using run_t    = m7_s3::live_write_config_t;
using defect_t = server_t::get_defect_t;

struct counts_t {
    std::size_t head = 0, get = 0, other = 0;
};

inline counts_t
since(server_t &server, std::size_t from)
{
    counts_t        c;
    std::lock_guard lock(server.mu);
    for (auto i = from; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        r.method == "HEAD" ? ++c.head : r.method == "GET" ? ++c.get : ++c.other;
    }
    return c;
}

inline std::size_t
cursor(server_t &server)
{
    std::lock_guard lock(server.mu);
    return server.log.size();
}

inline std::string
seed(server_t &server, immutable_kind_t kind, std::byte tag, std::size_t size = 100)
{
    std::vector<std::byte> raw(size, tag);
    const auto             id = sha256_hex(raw).value();
    std::lock_guard        lock(server.mu);
    server.objects[server.run_prefix + "lineage/" + std::string(kind_prefix(kind)) + "/" + id] = {
        std::string(reinterpret_cast<const char *>(raw.data()), raw.size()), "\"t\""};
    return id;
}

inline std::string
key_of(server_t &server, immutable_kind_t kind, const std::string &id)
{
    return server.run_prefix + "lineage/" + std::string(kind_prefix(kind)) + "/" + id;
}

inline void
exercise(server_t &server, const run_t &run, auto new_prefix)
{
    const auto     identity = format_hex32(mint_id128().value());
    constexpr auto node = immutable_kind_t::node, commit = immutable_kind_t::commit,
                   pack = immutable_kind_t::pack;
    const auto node_id = seed(server, node, std::byte{1}), commit_id = seed(server, commit, std::byte{2}),
               pack_id = seed(server, pack, std::byte{3}), bad_id = seed(server, node, std::byte{4}),
               short_id = seed(server, node, std::byte{5}), huge_id = seed(server, node, std::byte{6}),
               big_id = seed(server, node, std::byte{7}, 4000);
    const std::string missing(64, 'a');

    auto writer = s3_slot_store_t::loopback(run, access_t::provision, identity);
    CHECK(writer);
    auto store = s3_slot_store_t::loopback(run, access_t::attach, identity);
    CHECK(store);

    // Neither a different store nor the issuing writer can treat a public receipt as fresh.
    std::array<std::byte, 64> raw{};
    const auto                digest  = sha256(raw).value();
    const auto                hex     = format_hex64(digest);
    auto                      receipt = writer->put_immutable(node, hex, raw);
    CHECK(receipt && receipt->created);
    staged_ledger_t ledger;
    auto            start = cursor(server);
    CHECK(ledger.record(*store, node, digest, raw.size(), *receipt));
    auto checked = since(server, start);
    CHECK(checked.head == 2 && checked.get == 1 && !checked.other);
    start = cursor(server);
    CHECK(ledger.record(*writer, node, digest, raw.size(), *receipt));
    checked = since(server, start);
    CHECK(checked.head == 2 && checked.get == 1 && !checked.other);

    // Success: exactly one GET and no HEAD for a node and for a commit; the bytes are the stored bytes.
    auto mark = cursor(server);
    auto got  = store->get_immutable(node, node_id, k_max_node_bytes);
    auto c    = since(server, mark);
    CHECK(got && *got == std::vector<std::byte>(100, std::byte{1}) && c.get == 1 && !c.head && !c.other);
    {
        std::lock_guard lock(server.mu);
        CHECK(server.log.back().key == key_of(server, node, node_id) && server.log.back().status == 200);
    }
    mark = cursor(server);
    got  = store->get_immutable(commit, commit_id, k_max_commit_bytes);
    c    = since(server, mark);
    CHECK(got && *got == std::vector<std::byte>(100, std::byte{2}) && c.get == 1 && !c.head && !c.other);

    // A caller ceiling below the object size is a corruption error after a single GET; the class cap
    // is the other bound.
    mark = cursor(server);
    got  = store->get_immutable(node, big_id, 3999);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::corrupt && c.get == 1 && !c.head);

    // Packs keep the sizing HEAD and exact-length GET.
    mark = cursor(server);
    got  = store->get_immutable(pack, pack_id, k_max_pack_bytes);
    c    = since(server, mark);
    CHECK(got && got->size() == 100 && c.head == 1 && c.get == 1 && !c.other);

    // Absent object: not_found after one GET, never a HEAD follow-up.
    mark = cursor(server);
    got  = store->get_immutable(node, missing, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::not_found && c.get == 1 && !c.head && !c.other);

    // Malformed or short replies fail closed after one GET; an oversize header is refused before any body.
    server.defect_get(defect_t::bad_length, key_of(server, node, bad_id));
    mark = cursor(server);
    got  = store->get_immutable(node, bad_id, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::io_error && c.get == 1 && !c.head);

    server.defect_get(defect_t::oversize_length, key_of(server, node, huge_id));
    mark = cursor(server);
    got  = store->get_immutable(node, huge_id, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::corrupt && c.get == 1 && !c.head);

    server.defect_get(defect_t::short_body, key_of(server, node, short_id));
    mark = cursor(server);
    got  = store->get_immutable(node, short_id, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::short_object && c.get == 1 && !c.head);

    // A dropped reply is an attempted failure: no HEAD, no second sizing path.
    server.arm_stall(std::chrono::milliseconds(5), "GET", key_of(server, node, node_id));
    mark = cursor(server);
    got  = store->get_immutable(node, node_id, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::io_error && c.get == 1 && !c.head);

    // Transient 503 is retried inside max_retries=2 on the same one-GET path; one more is terminal.
    server.fault_get_503(2, key_of(server, node, node_id));
    mark = cursor(server);
    got  = store->get_immutable(node, node_id, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(got && got->size() == 100 && c.get == 3 && !c.head);
    server.fault_get_503(3, key_of(server, node, node_id));
    mark = cursor(server);
    got  = store->get_immutable(node, node_id, k_max_node_bytes);
    c    = since(server, mark);
    CHECK(!got && got.error().code == errc_t::io_error && c.get == 3 && !c.head);
    server.fault_get_503(0);

    // Request budget: admission used two; one more GET fits, the next is refused before the wire.
    {
        auto tight         = run;
        tight.max_requests = 3;
        auto limited       = s3_slot_store_t::loopback(tight, access_t::attach, identity);
        CHECK(limited);
        mark = cursor(server);
        CHECK(limited->get_immutable(node, node_id, k_max_node_bytes));
        auto refused = limited->get_immutable(node, node_id, k_max_node_bytes);
        c            = since(server, mark);
        CHECK(!refused && refused.error().code == errc_t::io_error && c.get == 1 && !c.head);
    }

    // Byte budget at the class cap: the worst case reserved is the limit itself. One byte short is
    // refused before the wire (no fallback to HEAD+GET); exactly the cap is admitted and refunded.
    {
        const auto fixed = server.slot_contract.size() + (std::string("M8.1/") + identity).size();
        for (const bool enough : {false, true}) {
            auto capped      = run;
            capped.max_bytes = fixed + k_max_node_bytes - (enough ? 0 : 1);
            auto limited     = s3_slot_store_t::loopback(capped, access_t::attach, identity);
            CHECK(limited);
            mark = cursor(server);
            got  = limited->get_immutable(node, node_id, k_max_node_bytes);
            c    = since(server, mark);
            if (enough) {
                CHECK(got && c.get == 1 && !c.head);
                // Only the 100 delivered bytes stay charged. Use the exact remaining budget.
                CHECK(limited->get_immutable(node, node_id, k_max_node_bytes - 100));
                c = since(server, mark);
                CHECK(c.get == 2 && !c.head && !c.other);
            }
            else
                CHECK(!got && got.error().code == errc_t::io_error && !c.get && !c.head && !c.other);
        }
    }

    // The separate M7 reader (own connection, not the borrowed slot client) still sizes with HEAD.
    server_t other;
    run_t    m7{"bucket", "us-east-1", new_prefix(), true, other.port};
    other.run_prefix = m7.prefix + "/";
    other.slots = other.mixed = true;
    other.start();
    const auto m7_id  = seed(other, node, std::byte{8});
    auto       reader = s3_slot_store_t::open(m7);
    CHECK(reader);
    mark = cursor(other);
    got  = reader->get_immutable(node, m7_id, k_max_node_bytes);
    c    = since(other, mark);
    CHECK(got && got->size() == 100 && c.head == 1 && c.get == 1 && !c.other);
    reader.reset();
    other.stop();
    CHECK(!other.violations && !other.signed_requests);
}

} // namespace slot_bounded
