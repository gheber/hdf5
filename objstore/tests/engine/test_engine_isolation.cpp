#include "test_journal.hpp"
#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

void
race(object_store_t &store, const sha256_t &c1)
{
    objstore_test::test_journal_t owner;
    const auto                    expected = reference_snapshots();
    const auto                    prior    = read_ref(store, "main").value();
    observed_store_t              losing_calls(store);
    auto                          reader = session_t::open_branch_read(store, "main", {}).value();
    auto first  = session_t::open_branch_write(store, *owner.journal, "main", {}).value();
    auto second = session_t::open_branch_write(losing_calls, *owner.journal, "main", {}).value();
    CHECK(reader->pinned_commit() == c1 && first->pinned_commit() == c1 && second->pinned_commit() == c1);
    CHECK(second->set_eoa(16384) && second->write(0, t1_write_payload(3, 17)));

    const auto c2     = write_c2(*first);
    const auto winner = read_ref(store, "main").value();
    CHECK(winner.head.tip_commit_id == c2 && winner.version_token != prior.version_token);
    check_reader(*reader, c1, expected[0]); // First read only after the branch has moved.
    check_reader(*session_t::open_branch_read(store, "main", {}).value(), c2, expected[1]);

    const auto lost = second->publish();
    CHECK(lost.status == publish_status_t::lost && second->state() == session_state_t::lost);
    CHECK(lost.error.code == errc_t::precondition_failed && lost.error.reason == reason_t::cas_lost);
    CHECK(lost.head.tip_commit_id == lost.commit_id && lost.commit_id != c2);
    CHECK(read_commit(store, format_hex64(lost.commit_id)).value().parent_id == c1);
    CHECK(second->publish().error.reason == reason_t::bad_state);
    CHECK(losing_calls.refs == 1);
    CHECK(std::get<if_match_t>(losing_calls.last_condition).expected_token == prior.version_token);
    check_ref(store, "main", winner);
    check_reader(*session_t::open_branch_read(store, "main", {}).value(), c2, expected[1]);
}

void
fork_isolation(object_store_t &store, const sha256_t &c1)
{
    objstore_test::test_journal_t owner;
    const auto                    main     = read_ref(store, "main").value();
    const auto                    expected = reference_snapshots();
    counted_store_t               create(store);
    const auto                    forked = fork_branch(create, *owner.journal, c1, "side");
    CHECK(create.writes() == 1 && create.refs == 1);
    CHECK(std::holds_alternative<if_none_match_star_t>(create.last_condition));
    CHECK(decode_ref(create.last_body).value() == forked.head);
    CHECK(forked.status == publish_status_t::published && forked.commit_id == c1);
    const auto side = read_ref(store, "side").value();
    CHECK(side.head == forked.head && side.head.tip_commit_id == c1);
    check_reader(*session_t::open_branch_read(store, "side", {}).value(), c1, expected[0]);
    counted_store_t retry(store);
    const auto      duplicate = fork_branch(retry, *owner.journal, c1, "side");
    CHECK(retry.writes() == 1 && retry.refs == 1);
    CHECK(std::holds_alternative<if_none_match_star_t>(retry.last_condition));
    CHECK(duplicate.commit_id == c1 && decode_ref(retry.last_body).value() == duplicate.head);
    CHECK(duplicate.error.code == errc_t::precondition_failed);
    CHECK(duplicate.status == publish_status_t::lost && duplicate.error.reason == reason_t::cas_lost);
    check_ref(store, "side", side);

    auto writer = session_t::open_branch_write(store, *owner.journal, "side", {}).value();
    CHECK(writer->pinned_commit() == c1 && writer->set_eoa(16384));
    const auto patch = t1_write_payload(3, 32);
    CHECK(writer->write(4090, patch));
    const auto child = writer->publish();
    CHECK(child.status == publish_status_t::published && child.commit_id != c1);
    const auto commit = read_commit(store, format_hex64(child.commit_id)).value();
    CHECK(commit.branch == "side" && commit.parent_id == c1);
    CHECK(read_ref(store, "side").value().head == child.head);
    auto changed = expected[0];
    std::ranges::copy(patch, changed.begin() + 4090);
    check_reader(*session_t::open_branch_read(store, "side", {}).value(), child.commit_id, changed);
    check_ref(store, "main", main);
    check_reader(*session_t::open_branch_read(store, "main", {}).value(), c1, expected[0]);
}

} // namespace

int
main()
{
    return run_test_main([] {
        for (auto test : {race, fork_isolation}) {
            scratch_dir_t dir("engine_isolation");
            auto          store   = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
            const auto    genesis = init_trace(*store, dir.external_root(), t1_trace(false));
            test(*store, write_c1(*store, genesis));
        }
    });
}
