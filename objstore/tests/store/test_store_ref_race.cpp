#include <array>
#include <optional>

#include <sys/file.h>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_process.hpp"

namespace {

using namespace objstore;
using namespace objstore_test;
using namespace objstore::test_hooks;

sha256_t
seed_commit(object_store_t &store, const char *branch, const std::optional<sha256_t> &parent = {})
{
    commit_t commit;
    commit.branch    = branch;
    commit.parent_id = parent;
    commit.op_id     = mint_id128().value();
    return write_commit(store, commit).value().id;
}

void
send_result(const fd_t &out, const write_ref_result_t &result)
{
    out.send(result.outcome);
    out.send(result.err);
    out.send(result.attempted_head);
    out.send_token(result.version_token);
}

write_ref_result_t
receive_result(const fd_t &in, deadline_t deadline)
{
    write_ref_result_t result;
    result.outcome        = in.receive<cas_outcome_t>(deadline);
    result.err            = in.receive<errc_t>(deadline);
    result.attempted_head = in.receive<ref_head_t>(deadline);
    result.version_token  = in.receive_token(deadline);
    return result;
}

loaded_ref_t
check_winner(object_store_t &store, const char *branch, const write_ref_result_t &winner)
{
    CHECK(winner.outcome == cas_outcome_t::ok && winner.err == errc_t::ok);
    CHECK(!winner.version_token.empty());
    const auto actual = read_ref(store, branch).value();
    CHECK(actual.head == winner.attempted_head && actual.version_token == winner.version_token);
    return actual;
}

void
test_lock_exclusion()
{
    const scratch_dir_t        dir("ref_lock");
    const local_store_config_t cfg{dir.lineage_root(), dir.external_root()};
    loaded_ref_t               initial;
    sha256_t                   child;
    {
        const auto store = local_store_t::open(cfg).value();
        const auto root  = seed_commit(*store, "lock_probe");
        child            = seed_commit(*store, "lock_probe", root);
        initial          = check_winner(*store, "lock_probe", create_ref(*store, "lock_probe", root));
        CHECK(initial.head.tip_commit_id == root);
    }

    pipe_t     paused, resume, result;
    children_t children;
    const auto deadline = children.deadline;
    children.start([&] {
        const auto          out = result.take_writer();
        const paused_hook_t hook(point_t::after_cas_compare, paused, resume, deadline);
        const auto          store = local_store_t::open(cfg).value();
        const auto          prior = read_ref(*store, "lock_probe").value();
        CHECK(prior.head == initial.head && prior.version_token == initial.version_token);
        const auto advanced = advance_ref(*store, "lock_probe", prior, child);
        CHECK(hook.status == 0);
        send_result(out, advanced);
        const auto events = lock_events();
        out.send(events.size());
        for (auto event : events)
            out.send(event);
    });
    paused.writer.close();
    resume.reader.close();
    result.writer.close();
    CHECK(paused.reader.receive<char>(deadline) == 'P');
    {
        const fd_t probe(::open((cfg.lineage_root / ".lock").c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC));
        CHECK(::flock(probe.fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        CHECK(::flock(probe.fd, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    }
    resume.writer.close();
    const auto advanced = receive_result(result.reader, deadline);
    using enum lock_event_t;
    constexpr std::array expected{acquire_ex, compare_ok, rename_done, release};
    CHECK(result.reader.receive<std::size_t>(deadline) == expected.size());
    for (auto event : expected)
        CHECK(result.reader.receive<lock_event_t>(deadline) == event);
    children.wait_all();
    const auto store   = local_store_t::open(cfg).value();
    const auto current = check_winner(*store, "lock_probe", advanced);
    CHECK(current.head.tip_commit_id == child && current.head.incarnation == initial.head.incarnation);
    CHECK(current.version_token != initial.version_token);
}

loaded_ref_t
race(const local_store_config_t &cfg, const std::optional<loaded_ref_t> &initial = {})
{
    constexpr std::size_t   n = 8;
    std::array<sha256_t, n> tips;
    {
        const auto              store = local_store_t::open(cfg).value();
        std::optional<sha256_t> parent;
        if (initial)
            parent = initial->head.tip_commit_id;
        for (auto &tip : tips)
            tip = seed_commit(*store, "race", parent);
    }

    pipe_t                ready, release;
    std::array<pipe_t, n> results;
    children_t            children;
    const auto            deadline = children.deadline;
    for (std::size_t i = 0; i < n; ++i) {
        children.start([&] {
            auto       notify = ready.take_writer();
            const auto gate   = release.take_reader();
            const auto out    = results[i].take_writer();
            for (auto &pipe : results) {
                pipe.reader.close();
                pipe.writer.close();
            }
            const auto   store = local_store_t::open(cfg).value();
            loaded_ref_t prior;
            if (initial) {
                prior = read_ref(*store, "race").value();
                CHECK(prior.head == initial->head && prior.version_token == initial->version_token);
            }
            notify.send('R');
            notify.close();
            gate.wait_release(deadline);
            send_result(out, initial ? advance_ref(*store, "race", prior, tips[i])
                                     : create_ref(*store, "race", tips[i]));
        });
        results[i].writer.close();
    }
    ready.writer.close();
    release.reader.close();
    for (std::size_t i = 0; i < n; ++i)
        CHECK(ready.reader.receive<char>(deadline) == 'R');
    release.writer.close(); // One EOF broadcasts to all eight waiting readers.

    std::optional<write_ref_result_t> winner;
    unsigned                          losses = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const auto result = receive_result(results[i].reader, deadline);
        CHECK(result.attempted_head.tip_commit_id == tips[i]);
        if (result.outcome == cas_outcome_t::ok) {
            CHECK(!winner);
            winner = result;
        }
        else {
            CHECK(result.outcome == cas_outcome_t::lost && result.err == errc_t::precondition_failed);
            CHECK(result.version_token.empty());
            ++losses;
        }
    }
    children.wait_all();
    CHECK(winner && losses == 7);
    const auto store   = local_store_t::open(cfg).value();
    const auto current = check_winner(*store, "race", *winner);
    if (initial) {
        CHECK(current.head.incarnation == initial->head.incarnation);
        CHECK(current.version_token != initial->version_token);
    }
    return current;
}

} // namespace

int
main()
{
    return run_test_main([] {
        test_lock_exclusion();
        const scratch_dir_t        dir("ref_race");
        const local_store_config_t cfg{dir.lineage_root(), dir.external_root()};
        const auto                 created = race(cfg);
        race(cfg, created);
    });
}
