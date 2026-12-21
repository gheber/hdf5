#include <algorithm>
#include <fstream>
#include <vector>

#include "test_journal.hpp"
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "store_test_common.hpp"
#include "t1_trace.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

void
test_session()
{
    objstore_test::test_journal_t owner;
    scratch_dir_t                 scratch("engine_session");
    auto                          expected = t1_base();
    {
        std::ofstream base(scratch.external_root() / "base", std::ios::binary);
        base.write(reinterpret_cast<const char *>(expected.data()), expected.size());
        base.close();
        CHECK(base);
    }
    auto local = local_store_t::open({scratch.lineage_root(), scratch.external_root()});
    CHECK(local);
    auto &store  = **local;
    auto  digest = sha256(expected);
    CHECK(digest);
    genesis_spec_t spec{"main", 12, commit_base_binding_t{"base", {}, expected.size(), *digest}, "T1"};
    const auto     genesis = create_genesis(store, *owner.journal, spec);
    CHECK(genesis.status == publish_status_t::published);
    auto initial = read_commit(store, format_hex64(genesis.commit_id));
    CHECK(initial && !initial->parent_id && initial->height == 0 && initial->provenance == "T1");
    CHECK(initial->base && initial->base->sha256 == *digest && !is_all_zero(initial->op_id));

    auto opened = session_t::open_branch_write(store, *owner.journal, spec.branch, {});
    CHECK(opened);
    auto &writer = **opened;
    CHECK(writer.state() == session_state_t::open && writer.pinned_commit() == genesis.commit_id);
    CHECK(writer.eoa() == 0 && writer.eof() == 16384 && writer.base_limit() == 16384);
    CHECK(writer.set_eoa(16384));
    auto first = t1_write_payload(1, 32);
    CHECK(writer.write(4090, first));
    std::ranges::copy(first, expected.begin() + 4090);
    CHECK(writer.stats().dirty == 2 && writer.stats().staged == 0);
    CHECK(writer.flush());
    CHECK(writer.stats().dirty == 0 && writer.stats().staged == 2 && writer.stats().packs_uploaded == 1);
    auto before = read_ref(store, spec.branch);
    CHECK(before && before->head == genesis.head);
    std::vector<std::byte> staged(64);
    CHECK(writer.read(4080, staged));
    CHECK(std::ranges::equal(staged, std::span(expected).subspan(4080, 64)));

    CHECK(writer.set_eoa(5000));
    CHECK(writer.eof() == 16384 && writer.base_limit() == 16384);
    CHECK(writer.truncate());
    CHECK(writer.eof() == 5000 && writer.base_limit() == 5000 && writer.stats().mask_from == 2);
    CHECK(writer.stats().dirty == 1 && writer.stats().staged == 1);
    std::fill(expected.begin() + 5000, expected.end(), std::byte{});
    CHECK(writer.set_eoa(16384));
    CHECK(writer.eof() == 5000);
    std::vector<std::byte> gap(100, std::byte{0xff});
    CHECK(writer.read(4990, gap));
    CHECK(std::ranges::equal(gap, std::span(expected).subspan(4990, 100)));
    CHECK(writer.truncate());
    CHECK(writer.eof() == 16384 && writer.base_limit() == 5000 && writer.stats().mask_from == 2);
    auto second = t1_write_payload(2, 17);
    CHECK(writer.write(9000, second));
    std::ranges::copy(second, expected.begin() + 9000);
    CHECK(writer.stats().dirty == 2 && writer.stats().staged == 1);
    CHECK(writer.flush());
    CHECK(writer.stats().dirty == 0 && writer.stats().staged == 3 && writer.stats().packs_uploaded == 2);
    CHECK(!writer.sticky_error());

    const auto published = writer.publish();
    CHECK(published.status == publish_status_t::published && published.error.code == errc_t::ok);
    CHECK(writer.state() == session_state_t::published);
    CHECK(writer.pinned_commit() == genesis.commit_id);
    auto again = writer.publish();
    CHECK(again.status == publish_status_t::refused && again.error.reason == reason_t::bad_state);
    CHECK(writer.state() == session_state_t::published);
    auto after = read_ref(store, spec.branch);
    CHECK(after && after->head == published.head && after->head.tip_commit_id == published.commit_id);
    CHECK(before->version_token != after->version_token);
    auto c1 = read_commit(store, format_hex64(published.commit_id));
    CHECK(c1 && c1->parent_id == genesis.commit_id && c1->op_id != initial->op_id);
    CHECK(c1->height == 1 && c1->eof == 16384 && c1->base_limit == 5000);
    auto root = read_node(store, format_hex64(c1->root_node_id));
    CHECK(root && root->level == 0);
    const auto &slots = root->slots;
    for (std::size_t i = 0; i < slots.size(); ++i)
        CHECK(slots[i].kind == (i < 3 ? slot_kind_t::page : slot_kind_t::empty));
    CHECK(slots[0].object_id != slots[1].object_id && slots[1].object_id == slots[2].object_id);
    CHECK(slots[0].byte_offset == 64 && slots[1].byte_offset == 64 && slots[2].byte_offset == 4160);
    for (const auto &slot : std::span(slots).first(2)) {
        auto pack = store.stat_immutable(immutable_kind_t::pack, format_hex64(slot.object_id));
        CHECK(pack && pack->size == 8264);
    }

    auto reopened = session_t::open_branch_read(store, spec.branch, {});
    CHECK(reopened);
    auto &reader = **reopened;
    CHECK(reader.pinned_commit() == published.commit_id);
    CHECK(reader.eoa() == 0 && reader.eof() == 16384 && reader.base_limit() == 5000);
    CHECK(reader.set_eoa(16384));
    std::vector<std::byte> actual(16384, std::byte{0xff});
    CHECK(reader.read(0, actual) && actual == expected);
    auto denied = reader.write(0, first);
    CHECK(!denied && denied.error().reason == reason_t::read_only);
    CHECK(reader.abort() && reader.state() == session_state_t::aborted);

    std::vector<std::byte> exported;
    CHECK(export_commit(store, published.commit_id, {},
                        [&](std::span<const std::byte> chunk) -> result_t<void> {
                            exported.insert(exported.end(), chunk.begin(), chunk.end());
                            return {};
                        }));
    CHECK(exported == expected);
    auto hash = sha256_hex(exported);
    CHECK(hash && *hash == "a376499950b63ee5cdf9aac9cbb8d2e3b58102197466ba954d63ce2f4b50e5eb");
}

} // namespace

int
main()
{
    return run_test_main(test_session);
}
