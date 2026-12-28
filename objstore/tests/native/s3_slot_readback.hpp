#pragma once

// Offline request counts and failure handling for live_write_config_t::immutable_readback.
#include <array>
#include <mutex>
#include <string>

namespace slot_readback {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;
using run_t    = m7_s3::live_write_config_t;
using mode_t   = m7_s3::immutable_readback_t;

struct counts_t {
    std::size_t put = 0, put_412 = 0, get = 0, other = 0;
};

// Counts requests for one immutable key since a log cursor.
inline counts_t
since(server_t &server, std::size_t from, const std::string &key)
{
    counts_t        c;
    std::lock_guard lock(server.mu);
    for (auto i = from; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        if (r.key != key)
            ++c.other;
        else if (r.method == "PUT")
            ++c.put, c.put_412 += r.status == 412;
        else if (r.method == "GET")
            ++c.get;
        else
            ++c.other;
    }
    return c;
}

inline std::size_t
cursor(server_t &server)
{
    std::lock_guard lock(server.mu);
    return server.log.size();
}

template <class prefix_t>
void
one_mode(mode_t mode, prefix_t new_prefix)
{
    const bool full = mode == mode_t::full, both = mode == mode_t::trust_200_and_412;
    server_t   server;
    run_t      run{"bucket", "us-east-1", new_prefix(), true, server.port};
    run.immutable_readback = mode;
    server.run_prefix      = run.prefix + "/";
    server.slots = server.mixed = true;
    server.tokens               = server_t::tokens_t::content;
    server.start();

    auto store = s3_slot_store_t::open(run);
    CHECK(store);

    const std::array<std::byte, 4> raw{std::byte{1}, std::byte{2}, std::byte{3},
                                       static_cast<std::byte>(mode)};
    const auto                     id  = sha256_hex(raw).value();
    const auto                     key = server.run_prefix + "lineage/packs/" + id;

    // Creation: one PUT, plus a verifying GET only in full mode.
    auto mark    = cursor(server);
    auto created = store->put_immutable(immutable_kind_t::pack, id, raw);
    auto c       = since(server, mark, key);
    CHECK(created && created->created && created->size == raw.size() && created->key == "packs/" + id);
    CHECK(created->sha256 == sha256(raw).value());
    CHECK(c.put == 1 && c.put_412 == 0 && c.get == (full ? 1u : 0u) && !c.other);

    // Reuse: 412 is verified in full and trust_200, trusted only in trust_200_and_412.
    mark       = cursor(server);
    auto reuse = store->put_immutable(immutable_kind_t::pack, id, raw);
    c          = since(server, mark, key);
    CHECK(reuse && !reuse->created && reuse->size == raw.size());
    CHECK(c.put == 1 && c.put_412 == 1 && c.get == (both ? 0u : 1u) && !c.other);

    // A local ID mismatch never reaches the wire, in any mode.
    mark       = cursor(server);
    auto wrong = store->put_immutable(immutable_kind_t::pack, std::string(64, '0'), raw);
    CHECK(!wrong && wrong.error().code == errc_t::invalid_argument && cursor(server) == mark);

    // A PUT failure is never replayed and never read back.
    const std::array<std::byte, 4> other{std::byte{9}, std::byte{9}, std::byte{9},
                                         static_cast<std::byte>(mode)};
    const auto                     other_id  = sha256_hex(other).value();
    const auto                     other_key = server.run_prefix + "lineage/packs/" + other_id;
    mark                                     = cursor(server);
    server.fault_next(server_t::fault_t::status_503, other_key);
    auto failed = store->put_immutable(immutable_kind_t::pack, other_id, other);
    c           = since(server, mark, other_key);
    CHECK(!failed && failed.error().code == errc_t::io_error && c.put == 1 && !c.get && !c.other);

    // Corrupt stored bytes under the ID. Only the explicit 412 trust accepts it.
    {
        std::lock_guard lock(server.mu);
        server.objects.at(key).body.front() ^= 1;
    }
    mark         = cursor(server);
    auto damaged = store->put_immutable(immutable_kind_t::pack, id, raw);
    c            = since(server, mark, key);
    if (both)
        CHECK(damaged && !damaged->created && !c.get);
    else
        CHECK(!damaged && damaged.error().code == errc_t::io_error && c.get == 1);
    CHECK(c.put == 1 && c.put_412 == 1);

    store.reset();
    server.stop();
    CHECK(!server.violations && !server.signed_requests);
}

template <class prefix_t>
void
exercise(prefix_t new_prefix)
{
    one_mode(mode_t::full, new_prefix);
    one_mode(mode_t::trust_200, new_prefix);
    one_mode(mode_t::trust_200_and_412, new_prefix);

    // An out-of-range value must fail closed, before any request.
    server_t server;
    run_t    run{"bucket", "us-east-1", new_prefix(), true, server.port};
    run.immutable_readback = static_cast<mode_t>(7);
    server.run_prefix      = run.prefix + "/";
    server.slots = server.mixed = true;
    server.start();
    CHECK(!s3_slot_store_t::open(run));
    server.stop();
    CHECK(server.log.empty());
}

} // namespace slot_readback
