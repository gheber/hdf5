#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>

#include "engine_fixture.hpp"
#include "test_journal.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using bytes_t = std::vector<std::byte>;

struct fixture_t : c1_fixture_t {
    bytes_t      original = reference_snapshots().front();
    loaded_ref_t prior    = read_ref(*store, "main").value();
    auto
    pin_reader()
    {
        return session_t::open_branch_read(*store, "main", {}).value();
    }

    auto
    reopen()
    {
        return local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    }

    void
    verify(session_t &pin, std::string_view branch, const publish_result_t &winner, const bytes_t &expected)
    {
        auto fresh = reopen();
        CHECK(read_ref(*fresh, branch).value().head == winner.head);
        auto reader = session_t::open_branch_read(*fresh, branch, {}).value();
        check_reader(*reader, winner.commit_id, expected);
        check_reader(pin, c1, original);
        auto old = session_t::open_commit(*fresh, c1, {}).value();
        check_reader(*old, c1, original);
    }
};

// Rendezvous after both intents are installed, before either backend CAS. A writer
// that fails during preparation must not strand its peer or the future's destructor.
struct gate_t {
    std::mutex              mutex;
    std::condition_variable ready;
    unsigned                arrived = 0;

    bool
    meet()
    {
        std::unique_lock lock(mutex);
        ++arrived;
        ready.notify_all();
        return ready.wait_for(lock, std::chrono::seconds(5), [&] { return arrived == 2; });
    }
};

struct contender_t : observed_store_t, test_journal_t {
    gate_t &gate;
    bool    met = false;

    contender_t(object_store_t &backend, gate_t &gate) : observed_store_t(backend), gate(gate)
    {
    }

    put_ref_result_t
    put_ref(std::string_view name, std::span<const std::byte> body, const ref_condition_t &cond) override
    {
        met = gate.meet();
        if (!met)
            return {cas_outcome_t::unknown, errc_t::uncertain, {}, "peer did not reach put_ref"};
        return observed_store_t::put_ref(name, body, cond);
    }
};

void
race(bool fork)
{
    fixture_t   f;
    auto        pin    = f.pin_reader();
    auto        second = f.reopen();
    gate_t      gate;
    contender_t a(*f.store, gate), b(*second, gate);
    bytes_t     left = f.original, right = f.original;
    auto        run = [&](contender_t &store, bytes_t &expected, std::byte value) {
        if (fork)
            return fork_branch(store, *store.journal, f.c1, "side");
        auto writer = session_t::open_branch_write(store, *store.journal, "main", {}).value();
        CHECK(writer->pinned_commit() == f.c1 && writer->set_eoa(expected.size()));
        auto patch = std::span(expected).subspan(4090, 32);
        std::ranges::fill(patch, value);
        CHECK(writer->write(4090, patch));
        return writer->publish();
    };
    auto task = std::async(std::launch::async, [&] { return run(a, left, std::byte{1}); });
    auto y    = run(b, right, std::byte{2});
    auto x    = task.get();
    CHECK(a.met && b.met && a.refs == 1 && b.refs == 1);
    CHECK(x.op != y.op);
    const bool  first = x.status == publish_status_t::published;
    const auto &win   = first ? x : y;
    const auto &loss  = first ? y : x;
    CHECK(win.status == publish_status_t::published && loss.status == publish_status_t::lost);
    CHECK(loss.error.reason == reason_t::cas_lost && loss.error.code == errc_t::precondition_failed);
    if (fork) {
        CHECK(std::holds_alternative<if_none_match_star_t>(a.last_condition));
        CHECK(std::holds_alternative<if_none_match_star_t>(b.last_condition));
        CHECK(x.commit_id == f.c1 && y.commit_id == f.c1 && x.head.incarnation != y.head.incarnation);
        check_ref(*f.store, "main", f.prior);
    }
    else {
        CHECK(std::get<if_match_t>(a.last_condition).expected_token == f.prior.version_token);
        CHECK(std::get<if_match_t>(b.last_condition).expected_token == f.prior.version_token);
        CHECK(x.commit_id != y.commit_id);
    }
    f.verify(*pin, fork ? "side" : "main", win, first ? left : right);
}

struct retry_store_t : observed_store_t {
    using observed_store_t::observed_store_t;
    bool            delayed  = false;
    unsigned        attempts = 0;
    std::string     branch;
    bytes_t         original;
    ref_condition_t condition;
    bool            identical = false;
    cas_outcome_t   first = cas_outcome_t::unknown, retry = cas_outcome_t::unknown;

    put_ref_result_t
    put_ref(std::string_view name, std::span<const std::byte> body, const ref_condition_t &cond) override
    {
        if (++attempts == 1) {
            branch = name;
            original.assign(body.begin(), body.end());
            condition = cond;
        }
        else if (attempts == 2) {
            identical =
                name == branch && std::ranges::equal(body, original) &&
                std::get<if_match_t>(cond).expected_token == std::get<if_match_t>(condition).expected_token;
            // The retry has already checked the old token. Deliver the parked request now.
            if (delayed)
                first = observed_store_t::put_ref(branch, original, condition).outcome;
            auto result = observed_store_t::put_ref(name, body, cond);
            retry       = result.outcome;
            if (delayed)
                return result;
        }
        return {cas_outcome_t::unknown, errc_t::uncertain, {}, "no reply"};
    }
};

void
retry(bool delayed)
{
    fixture_t      f;
    auto           pin = f.pin_reader();
    test_journal_t owner;
    retry_store_t  store(*f.store);
    store.delayed = delayed;
    auto writer   = session_t::open_branch_write(store, *owner.journal, "main", {}).value();
    auto expected = f.original;
    expected.back() ^= std::byte{1};
    CHECK(writer->set_eoa(expected.size()) &&
          writer->write(expected.size() - 1, std::span(expected).last(1)));
    auto result = writer->publish();
    CHECK(result.status == publish_status_t::unknown && result.intent_digest && store.attempts == 1);
    check_ref(*f.store, "main", f.prior);
    CHECK(writer->reconcile(1).value().retryable);
    auto attempt = writer->retry_exact().value();
    CHECK(attempt.attempted && attempt.outcome == recovery_outcome_t::unknown && !attempt.backend_violation);
    CHECK(writer->state() == session_state_t::unknown && store.identical && store.attempts == 2);
    if (delayed)
        CHECK(store.first == cas_outcome_t::ok && store.retry == cas_outcome_t::lost);
    else
        CHECK(store.refs == 1 && store.retry == cas_outcome_t::ok);
    auto proof = writer->reconcile(1).value();
    CHECK(proof.outcome == recovery_outcome_t::ok && !proof.attempted && !proof.backend_violation);
    CHECK(writer->state() == session_state_t::published && store.attempts == 2);
    f.verify(*pin, "main", result, expected);
}
} // namespace

int
main()
{
    return run_test_main([] {
        race(false);
        race(true);
        retry(true);
        retry(false);
    });
}
