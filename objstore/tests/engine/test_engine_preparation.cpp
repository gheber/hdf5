#include <algorithm>
#include <sys/stat.h>

#include "counted_store.hpp"
#include "engine_fixture.hpp"
#include "publication.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using kind_t = immutable_kind_t;

// Test-only witness: persist the engine's actual ledger before the first ref call.
// Decode the record independently of the store calls we compare it with.
struct witness_t : counted_store_t, publication_observer_t {
    using counted_store_t::counted_store_t;
    scratch_dir_t                   scratch{"preparation"};
    std::optional<journal_intent_t> intent;
    std::vector<staged_object_t>    uploads;
    std::string                     forbidden_node;
    std::optional<kind_t>           bad_version;
    unsigned                        node_stats         = 0;
    bool                            change_during_read = false;
    bool                            corrupt_pack       = false;

    std::string
    version(std::string_view id) const
    {
        return std::string("v\0", 2) + std::string(id);
    }

    result_t<put_receipt_t>
    put_immutable(kind_t kind, std::string_view id, std::span<const std::byte> data) override
    {
        CHECK(!intent);
        auto put = counted_store_t::put_immutable(kind, id, data);
        CHECK(put);
        uploads.push_back({kind, sha256(data).value(), data.size(), version(id)});
        put->version = bad_version == kind ? "wrong" : version(id);
        return put;
    }

    result_t<object_meta_t>
    stat_immutable(kind_t kind, std::string_view id) override
    {
        CHECK(id != forbidden_node);
        auto meta = counted_store_t::stat_immutable(kind, id);
        if (meta)
            meta->version = version(id);
        if (kind == kind_t::node && ++node_stats == 2 && change_during_read && meta)
            meta->version += "changed";
        return meta;
    }

    result_t<std::vector<std::byte>>
    get_immutable(kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        CHECK(id != forbidden_node);
        auto bytes = counted_store_t::get_immutable(kind, id, limit);
        if (bytes && kind == kind_t::pack && corrupt_pack)
            bytes->back() ^= std::byte{1};
        return bytes;
    }

    void
    prepared(const prepared_publication_t &p) override
    {
        CHECK(!intent && refs == 0);
        auto dir = scratch.lineage_root().parent_path() / "journal";
        CHECK(::mkdir(dir.c_str(), 0700) == 0);
        auto journal = local_journal_t::open(dir, {"engine", {1}}).value();
        CHECK(journal->persist(p.op, p.kind, p.request, p.ledger));
        intent = journal->load(p.op).value();
    }

    put_ref_result_t
    put_ref(std::string_view name, std::span<const std::byte> body, const ref_condition_t &condition) override
    {
        CHECK(intent && refs == 0);
        const auto &request = intent->request;
        CHECK(name == request.branch() && std::ranges::equal(body, request.body()));
        CHECK(condition.index() == request.condition().index());
        if (request.prior())
            CHECK(std::get<if_match_t>(condition).expected_token == request.prior()->version_token);
        else
            CHECK(std::holds_alternative<if_none_match_star_t>(condition));
        return counted_store_t::put_ref(name, body, condition);
    }

    void
    check(publication_kind_t kind, const publish_result_t &result, std::vector<staged_object_t> expected)
    {
        CHECK(result.status == publish_status_t::published && refs == 1);
        CHECK(intent && intent->kind == kind && intent->request.head() == result.head);
        CHECK(ref_reads == static_cast<unsigned>(kind == publication_kind_t::advance));
        CHECK(std::ranges::is_permutation(intent->staged, expected));
        auto commit = read_commit(*this, format_hex64(result.commit_id)).value();
        CHECK((intent->op == commit.op_id) == (kind != publication_kind_t::fork));
    }
};

void
creation()
{
    base_fixture_t f;
    witness_t      genesis(*f.store);
    auto           g = create_genesis(genesis, {"empty", 12, {}, {}});
    CHECK(genesis.commits == 1);
    genesis.check(publication_kind_t::genesis, g, genesis.uploads);
    witness_t fork(*f.store);
    auto      side = fork_branch(fork, g.commit_id, "side");
    CHECK(fork.uploads.empty() && side.commit_id == g.commit_id);
    fork.check(publication_kind_t::fork, side, {});
    witness_t invalid(*f.store);
    CHECK(fork_branch(invalid, sha256_t{42}, "absent").status == publish_status_t::refused);
    CHECK(!invalid.intent && !invalid.writes());
}

constexpr std::uint64_t      page = 4096;
const std::vector<std::byte> a(page, std::byte{1}), b(page, std::byte{2});

void
evidence()
{
    base_fixture_t f;
    auto           prior = read_ref(*f.store, "main").value();
    witness_t      store(*f.store);
    auto           writer = session_t::open_branch_write(store, "main", {}).value();
    CHECK(writer->set_eoa(2 * page) && writer->truncate());
    CHECK(writer->write(0, a) && writer->flush());
    CHECK(writer->write(0, a) && writer->flush());
    CHECK(writer->write(0, b));
    auto result = writer->publish();
    CHECK(store.packs == 3 && store.nodes == 1 && store.commits == 1);
    auto expected = store.uploads;
    CHECK(expected[0] == expected[1] && expected[0] != expected[2]);
    expected.erase(expected.begin()); // Retain one copy even though b superseded a.
    store.check(publication_kind_t::advance, result, expected);
    CHECK(store.intent->request.prior()->head == prior.head);
    CHECK(store.intent->request.prior()->version_token == prior.version_token);
}

void
reuse(bool replace, bool drift)
{
    base_fixture_t f;
    // End at a leaf boundary so the unedited sibling needs no cutoff inspection.
    constexpr auto end  = 2 * k_node_fanout_m1 * page;
    auto           seed = session_t::open_branch_write(*f.store, "main", {4164}).value();
    CHECK(seed->set_eoa(end) && seed->write(0, a) && seed->write(end - page, b));
    auto pin = seed->publish();
    CHECK(pin.status == publish_status_t::published);
    auto      root = read_commit(*f.store, format_hex64(pin.commit_id)).value().root_node_id;
    auto      node = read_node(*f.store, format_hex64(root)).value();
    witness_t store(*f.store);
    auto      writer = session_t::open_branch_write(store, "main", {4164}).value();
    if (replace)
        CHECK(writer->truncate()); // Mask the whole inherited tree before recreating it.
    else
        store.forbidden_node = format_hex64(node.slots[1].object_id);
    CHECK(writer->set_eoa(end) && writer->write(0, a));
    if (replace)
        CHECK(writer->write(end - page, b));
    store.change_during_read = drift;
    auto result              = writer->publish();
    CHECK(store.nodes == 0);
    if (drift) {
        CHECK(store.node_stats == 2 && !store.intent && !store.refs && !store.commits);
        CHECK(result.status == publish_status_t::refused && result.error.code == errc_t::corrupt);
        return;
    }
    auto expected = store.uploads;
    auto add_node = [&](sha256_t id) {
        expected.push_back({kind_t::node, id, k_node_total_bytes_m1, store.version(format_hex64(id))});
    };
    add_node(root);
    add_node(node.slots[0].object_id);
    if (replace)
        add_node(node.slots[1].object_id);
    store.check(publication_kind_t::advance, result, expected);
}

void
veto(kind_t kind, bool corrupt_reuse = false)
{
    base_fixture_t f;
    auto           prior = read_ref(*f.store, "main").value();
    witness_t      store(*f.store);
    auto           writer = session_t::open_branch_write(store, "main", {}).value();
    CHECK(writer->set_eoa(2 * page) && writer->truncate());
    if (corrupt_reuse) {
        CHECK(writer->write(0, a) && writer->flush());
        store.corrupt_pack = true;
    }
    else
        store.bad_version = kind;
    CHECK(writer->write(0, a));
    if (kind == kind_t::pack) {
        check_error(writer->flush(), errc_t::corrupt, reason_t::upload_failed);
        store.bad_version.reset();
        store.corrupt_pack = false;
        CHECK(writer->flush() && writer->sticky_error());
    }
    auto result = writer->publish();
    CHECK(result.status == publish_status_t::refused && result.error.code == errc_t::corrupt);
    CHECK(result.error.reason == (kind == kind_t::pack ? reason_t::sticky_error : reason_t::upload_failed));
    CHECK(!store.intent && !store.refs);
    check_ref(*f.store, "main", prior);
}
} // namespace

int
main()
{
    return run_test_main([] {
        creation();
        evidence();
        for (bool replace : {false, true}) {
            reuse(replace, false);
            reuse(replace, true);
        }
        for (auto kind : {kind_t::pack, kind_t::node, kind_t::commit})
            veto(kind);
        veto(kind_t::pack, true);
    });
}
