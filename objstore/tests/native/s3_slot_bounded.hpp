#pragma once

// Whole node and commit reads on an admitted loopback slot client are one bounded GET, with no
// sizing HEAD. Packs, the separate M7 reader and every failure keep their established behavior.
#include <algorithm>
#include <chrono>
#include <cstring>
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

inline counts_t
since_key(server_t &server, std::size_t from, const std::string &key)
{
    counts_t        c;
    std::lock_guard lock(server.mu);
    for (auto i = from; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        if (r.key != key)
            continue;
        r.method == "HEAD" ? ++c.head : r.method == "GET" ? ++c.get : ++c.other;
    }
    return c;
}

inline std::size_t
traced(std::string_view op, immutable_kind_t kind)
{
    return static_cast<std::size_t>(std::ranges::count_if(
        nt::trace().requests, [&](const auto &r) { return r.op == op && r.kind == kind; }));
}

inline void
put_le(std::vector<std::byte> &wire, std::size_t offset, std::uint32_t value, unsigned width = 4)
{
    for (unsigned i = 0; i < width; ++i)
        wire.at(offset + i) = static_cast<std::byte>(value >> (8 * i));
}

// The real engine over the real slot store, seen through nt::observe: a scoped cold read must send one
// checked range GET and no pack HEAD; a strict warm hit must HEAD the pack and not refetch it; and a pack
// whose total differs from the scoped claim must be refused.
inline void
scoped_observed(server_t &server, const run_t &run, const std::string &identity, s3_slot_store_t &writer)
{
    constexpr std::size_t  page      = 4096;
    constexpr auto         pack_kind = immutable_kind_t::pack;
    std::vector<std::byte> payload(3 * page, std::byte{17});
    payload[page]     = std::byte{42};
    payload[2 * page] = std::byte{43};
    const auto pack   = write_pack(writer, 12, payload);
    CHECK(pack);

    std::vector<std::byte> leaf(80);
    std::memcpy(leaf.data(), "H5OSSCP1", 8);
    put_le(leaf, 8, 1, 2);
    put_le(leaf, 10, 12, 1);
    put_le(leaf, 12, 1, 2);
    put_le(leaf, 28, crc32c(std::span(leaf).first(28)));
    put_le(leaf, 36, 3);
    put_le(leaf, 40, 1);
    put_le(leaf, 44, crc32c(std::span(payload).subspan(page, page)));
    std::memcpy(leaf.data() + 48, pack->id.data(), 32);
    const auto leaf_id = sha256(leaf).value();
    CHECK(writer.put_immutable(immutable_kind_t::node, format_hex64(leaf_id), leaf));

    commit_t c;
    c.branch       = "main";
    c.op_id        = mint_id128().value();
    c.height       = 1;
    c.eof          = page;
    c.root_node_id = leaf_id;
    auto wire      = encode_commit(c).value();
    put_le(wire, 8, 3, 2);
    put_le(wire, 172, crc32c(std::span(wire).first(172)));
    put_le(wire, wire.size() - 4, crc32c(std::span(wire).first(wire.size() - 4)));
    const auto pin = sha256(wire).value();
    CHECK(writer.put_immutable(immutable_kind_t::commit, format_hex64(pin), wire));

    const auto  pack_key = key_of(server, pack_kind, pack->id_hex);
    std::string intact;
    {
        std::lock_guard lock(server.mu);
        intact = server.objects.at(pack_key).body;
    }
    CHECK(intact.size() == 64 + 3 * (page + 4));
    auto set_body = [&](std::string body) {
        std::lock_guard lock(server.mu);
        server.objects.at(pack_key).body = std::move(body);
    };
    const auto want   = std::span(payload).subspan(page, 2);
    auto       attach = [&] {
        auto s = s3_slot_store_t::loopback(run, access_t::attach, identity);
        CHECK(s);
        return s;
    };
    auto open = [&](object_store_t &observer, std::size_t cache) {
        engine_config_t cfg;
        cfg.page_cache_max = cache;
        auto reader        = session_t::open_commit(observer, pin, cfg);
        CHECK(reader && (*reader)->set_eoa(page));
        return std::move(*reader);
    };
    const std::vector<std::byte> untouched(2, std::byte{77});
    auto                         read = [&](session_t &reader) {
        std::vector<std::byte> out = untouched;
        auto                   r   = reader.read(0, out);
        CHECK(r ? std::ranges::equal(out, want) : out == untouched);
        return r;
    };
    auto fresh_trace = [] {
        nt::trace()         = {};
        nt::trace().enabled = true;
    };

    // Cold, no cache: the observer must forward the slot store's claim and the engine must trust it.
    {
        auto store = attach();
        fresh_trace();
        auto observer = nt::observe(*store);
        CHECK(observer->checks_pack_size_on_get());
        auto       reader = open(*observer, 0);
        const auto mark   = cursor(server);
        CHECK(read(*reader));
        const auto k = since_key(server, mark, pack_key);
        CHECK(k.get == 1 && !k.head && !k.other);
        CHECK(traced("get_immutable_range", pack_kind) == 1 && !traced("stat_immutable", pack_kind));
        CHECK(!nt::trace().lost);
    }

    // Strict warm hit on the same session: one pack HEAD, no pack GET.
    {
        auto store = attach();
        fresh_trace();
        auto observer = nt::observe(*store);
        auto reader   = open(*observer, 1);
        CHECK(read(*reader));
        const auto cold = cursor(server);
        CHECK(read(*reader));
        const auto k = since_key(server, cold, pack_key);
        CHECK(k.head == 1 && !k.get && !k.other);
        CHECK(traced("get_immutable_range", pack_kind) == 1 && traced("stat_immutable", pack_kind) == 1);

        // A longer pack is caught by the warm stat alone.
        set_body(intact + 'x');
        const auto grown = cursor(server);
        const auto r     = read(*reader);
        const auto g     = since_key(server, grown, pack_key);
        CHECK(!r && r.error().code == errc_t::corrupt && g.head == 1 && !g.get);
        set_body(intact);
    }

    // Cold wrong total, longer and shorter: refused by the checked GET itself, with no pack HEAD.
    for (const bool longer : {true, false}) {
        auto store = attach();
        fresh_trace();
        auto observer = nt::observe(*store);
        auto reader   = open(*observer, 0);
        set_body(longer ? intact + 'x' : intact.substr(0, intact.size() - 1));
        const auto mark = cursor(server);
        CHECK(!read(*reader));
        const auto k = since_key(server, mark, pack_key);
        CHECK(k.get == 1 && !k.head && !k.other && !traced("stat_immutable", pack_kind));
        set_body(intact);
    }
    // Restored bytes read again, so the damage was only the length.
    {
        auto store    = attach();
        auto observer = nt::observe(*store);
        CHECK(read(*open(*observer, 0)));
    }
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

    scoped_observed(server, run, identity, *writer);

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
