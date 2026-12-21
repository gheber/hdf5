#include <future>
#include <sys/stat.h>

#include "objstore/publication_recovery.hpp"

#include "objstore/local_store.hpp"
#include "recovery_oracle.hpp"
#include "scripted_store.hpp"
#include "store_test_process.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
namespace fs = std::filesystem;

constexpr id128_t       our_op{2};
const journal_binding_t binding{"fixture/store", {1}};
using verdict_t = recovery_outcome_t;

auto
open_journal(const fs::path &root)
{
    auto journal = local_journal_t::open(root / "journal", binding);
    CHECK(journal);
    return std::move(*journal);
}

sha256_t
stage(object_store_t &store, id128_t op, std::optional<sha256_t> parent = {},
      staged_ledger_t *ledger = nullptr)
{
    commit_t commit;
    commit.branch    = "main";
    commit.op_id     = op;
    commit.parent_id = parent;
    auto result      = write_commit(store, commit);
    CHECK(result && result->receipt.created);
    if (ledger) {
        auto bytes = encode_commit(commit);
        CHECK(bytes &&
              ledger->record(store, immutable_kind_t::commit, result->id, bytes->size(), result->receipt));
    }
    return result->id;
}

loaded_ref_t
seed(const fs::path &root)
{
    auto store = local_store_t::open({root / "lineage", root / "external"});
    CHECK(store);
    auto genesis = create_ref(**store, "main", stage(**store, {1}));
    CHECK(genesis.outcome == cas_outcome_t::ok && !genesis.version_token.empty());
    return {genesis.attempted_head, genesis.version_token};
}

void
hold_release(const fs::path &root, const loaded_ref_t &prior)
{
    auto local = local_store_t::open({root / "lineage", root / "external", false});
    CHECK(local);
    scripted_store_t store(**local, root / "trace", {{1, delivery_t::drop, reply_t::timeout, "gate"}});
    auto             tip = stage(store, our_op, prior.head.tip_commit_id);
    auto pending = std::async(std::launch::async, [&] { return advance_ref(store, "main", prior, tip); });
    store.wait_held("gate");
    auto parked = load_trace(root / "trace");
    CHECK(parked.ref_requests() == 1 && parked.deliveries.size() == 1);
    CHECK(parked.delivery(1, "parked").seq > parked.ref_request(1).seq);
    CHECK(parked.mutations.empty() && parked.observations.empty());
    store.release("gate");
    auto result = pending.get();
    CHECK(result.outcome == cas_outcome_t::unknown && result.err == errc_t::uncertain);
    auto done = load_trace(root / "trace");
    CHECK(done.deliveries.size() == 2 && done.mutations.empty());
    CHECK(done.delivery(1, "parked").seq < done.delivery(1, "dropped").seq);
    CHECK(done.delivery(1, "dropped").seq < done.observation(1).seq);
    auto current = read_ref(store, "main");
    CHECK(current && current->head == prior.head && current->version_token == prior.version_token);
}

void
writer(const fs::path &root, const loaded_ref_t &prior, bool sibling)
{
    auto local = local_store_t::open({root / "lineage", root / "external", false});
    CHECK(local);
    scripted_store_t store(**local, root / "trace",
                           {{1, delivery_t::deliver, reply_t::lost_reply, sibling ? "first" : ""}});
    auto             journal = open_journal(root);
    staged_ledger_t  ledger;
    auto             ours    = stage(store, our_op, prior.head.tip_commit_id, &ledger);
    auto             request = prepare_advance_ref("main", prior, ours);
    CHECK(request && journal->persist(our_op, publication_kind_t::advance, *request, ledger));
    auto send  = [&] { return submit_ref(store, *request); };
    auto other = [&](const loaded_ref_t &base) {
        auto tip = stage(store, {3}, base.head.tip_commit_id);
        CHECK(advance_ref(store, "main", base, tip).outcome == cas_outcome_t::ok);
    };
    write_ref_result_t result;
    if (sibling) {
        auto pending = std::async(std::launch::async, send);
        store.wait_held("first");
        other(prior);
        store.release("first");
        result = pending.get();
    }
    else {
        result       = send();
        auto current = read_ref(store, "main");
        CHECK(current && current->head == result.attempted_head);
        other(*current);
    }
    CHECK(result.outcome == cas_outcome_t::unknown && result.err == errc_t::uncertain);
    CHECK(result.version_token.empty() && result.attempted_head.tip_commit_id == ours);
    auto encoded = encode_ref(result.attempted_head);
    CHECK(encoded && std::ranges::equal(*encoded, load_trace(root / "trace").ref_request(1).body));
    ::_exit(0); // No store or emulator teardown.
}

void
check_history(const fs::path &root, const loaded_ref_t &prior, bool sibling)
{
    auto t = load_trace(root / "trace");
    CHECK(t.requests.size() == 4 && t.ref_requests() == 2);
    CHECK(t.deliveries.size() == (sibling ? 3u : 2u));
    CHECK(t.mutations.size() == 2 && t.observations.size() == 2);
    auto first = t.mutation(1);
    auto last  = t.mutation(2);
    CHECK(first && first->applied == !sibling && first->cas == (sibling ? "lost" : "ok"));
    CHECK(last && last->applied && last->cas == "ok" && !last->token.empty());
    CHECK(t.observation(1).cas == "unknown" && t.observation(1).err == "uncertain");
    CHECK(t.observation(2).cas == "ok");
    if (sibling) {
        CHECK(t.delivery(1, "parked").seq < t.ref_request(2).seq);
        CHECK(t.observation(2).seq < t.delivery(1, "arrived").seq);
    }
    else {
        CHECK(!first->token.empty() && first->token != prior.version_token);
        CHECK(t.observation(1).seq < t.ref_request(2).seq);
    }

    auto local = local_store_t::open({root / "lineage", root / "external", false});
    CHECK(local);
    auto current = (*local)->get_ref("main");
    CHECK(current && current->body == t.ref_request(2).body && current->version_token == last->token);
    auto parent = prior.head.tip_commit_id;
    for (unsigned n : {1u, 2u}) {
        const auto &r = t.ref_request(n);
        CHECK(r.branch == "main" && r.seq < t.delivery(n, "arrived").seq);
        CHECK(t.delivery(n, "arrived").seq < t.mutation(n)->seq && t.mutation(n)->seq < t.observation(n).seq);
        CHECK(std::get<if_match_t>(r.cond).expected_token ==
              (n == 1 || sibling ? prior.version_token : first->token));
        auto head = decode_ref(r.body);
        CHECK(head && head->incarnation == prior.head.incarnation);
        auto commit = read_commit(**local, format_hex64(head->tip_commit_id));
        CHECK(commit && commit->branch == r.branch && commit->parent_id == parent);
        CHECK(commit->op_id == (n == 1 ? our_op : id128_t{3}));
        if (!sibling)
            parent = head->tip_commit_id;
    }
}

void
recover(const fs::path &root, std::string_view head, std::string_view token)
{
    auto h0 = decode_ref(bytes_of_hex(head));
    CHECK(h0);
    oracle::frozen_t attempt{"main", our_op, {*h0, string_of_hex(token)}};
    auto             local = local_store_t::open({root / "lineage", root / "external", false});
    CHECK(local);
    // Both tips belong to the other writer. Only the second commit distinguishes the cases.
    oracle::read_only_view_t limited(**local);
    CHECK(oracle::decide(limited, attempt, 1) == oracle::verdict_t::unknown);
    CHECK(limited.writes == 0 && limited.ref_reads == 1 && limited.commit_reads == 1);
    oracle::read_only_view_t view(**local);
    auto                     verdict = oracle::decide(view, attempt, 2);
    CHECK(view.writes == 0 && view.ref_reads == 1 && view.commit_reads == 2);
    CHECK(verdict != oracle::verdict_t::unknown);
    auto journal = open_journal(root);
    for (unsigned limit : {0u, 1u, 2u}) {
        oracle::read_only_view_t backend(**local);
        auto                     proof = reconcile(backend, binding, *journal, our_op, limit);
        auto expected                  = verdict == oracle::verdict_t::ok ? verdict_t::ok : verdict_t::lost;
        CHECK(proof.outcome == (limit < 2 ? verdict_t::unknown : expected));
        CHECK(!proof.retryable && !proof.attempted);
        CHECK(backend.writes == 0 && backend.ref_reads == 1 && backend.commit_reads == 1 + limit);
        CHECK(!retry_exact(backend, binding, *journal, our_op).attempted && backend.writes == 0);
    }
    oracle::read_only_view_t cleanup(**local);
    auto                     limited_result = retire(cleanup, binding, *journal, our_op, 1);
    CHECK(limited_result.cleanup == cleanup_t::refused && journal->load(our_op));
    auto result = retire(cleanup, binding, *journal, our_op, 2);
    CHECK(result.proof.outcome == (verdict == oracle::verdict_t::ok ? verdict_t::ok : verdict_t::lost));
    CHECK(result.cleanup == cleanup_t::retired && !journal->load(our_op));
    CHECK(cleanup.ref_reads == 2 && cleanup.commit_reads == 5 && cleanup.writes == 0);
    std::ofstream out(root / "verdict");
    out << (verdict == oracle::verdict_t::ok ? "ok" : "lost") << '\n';
    out.close();
    CHECK(out);
}

void
retry_case(const fs::path &root, const loaded_ref_t &prior, std::string_view scenario)
{
    auto local = local_store_t::open({root / "lineage", root / "external", false});
    CHECK(local);
    const bool       race = scenario == "retry_race";
    scripted_store_t store(**local, root / "trace",
                           {{1, delivery_t::drop, reply_t::timeout, ""},
                            {2, delivery_t::deliver, reply_t::real, race ? "retry" : ""}});
    auto             journal = open_journal(root);
    staged_ledger_t  ledger;
    auto             tip     = stage(store, our_op, prior.head.tip_commit_id, &ledger);
    auto             request = prepare_advance_ref("main", prior, tip);
    CHECK(request && journal->persist(our_op, publication_kind_t::advance, *request, ledger));
    CHECK(submit_ref(store, *request).outcome == cas_outcome_t::unknown);
    journal.reset();
    journal    = open_journal(root);
    auto first = reconcile(store, binding, *journal, our_op, 1);
    CHECK(first.outcome == verdict_t::unknown && first.retryable);
    CHECK(retire(store, binding, *journal, our_op, 1).cleanup == cleanup_t::refused);
    auto retry = [&] { return retry_exact(store, binding, *journal, our_op); };
    if (scenario == "retry_refusal") {
        CHECK(!retry_exact(store, {"other", binding.lineage}, *journal, our_op).attempted);
        CHECK(!retry_exact(store, {binding.store_namespace, {9}}, *journal, our_op).attempted);
        CHECK(journal->persist({4}, publication_kind_t::advance, *request, ledger));
        CHECK(!retry_exact(store, binding, *journal, {4}).attempted); // Wrong target op.
        auto unchanged = reconcile(store, binding, *journal, {4}, 2);
        CHECK(unchanged.outcome == verdict_t::unknown && !unchanged.retryable && !unchanged.attempted);
        auto missing = prepare_create_ref("fork", {7});
        CHECK(missing && journal->persist({5}, publication_kind_t::fork, *missing, {}));
        CHECK(!retry_exact(store, binding, *journal, {5}).attempted);
        auto file =
            root / "journal" / ("intent-" + format_hex32(binding.lineage) + '-' + format_hex32(our_op));
        fs::resize_file(file, 1);
        CHECK(!retry().attempted); // A previous observation cannot substitute for a fresh load.
        CHECK(load_trace(root / "trace").requests.size() == 2);

        // The exact request wins, but intent {4} names the wrong operation.
        CHECK(submit_ref(store, *request).outcome == cas_outcome_t::ok);
        auto mismatch = reconcile(store, binding, *journal, {4}, 2);
        CHECK(mismatch.outcome == verdict_t::unknown && !mismatch.retryable && !mismatch.attempted);
        CHECK(retire(store, binding, *journal, our_op, 2).cleanup == cleanup_t::refused);
        CHECK(fs::file_size(file) == 1);
        CHECK(retire(store, binding, *journal, {4}, 2).cleanup == cleanup_t::refused);
        CHECK(journal->load({4}));
        CHECK(load_trace(root / "trace").requests.size() == 3);
        return;
    }
    if (race) {
        auto pending = std::async(std::launch::async, retry);
        store.wait_held("retry");
        CHECK(submit_ref(store, *request).outcome == cas_outcome_t::ok);
        store.release("retry");
        auto refused = pending.get();
        CHECK(refused.attempted && refused.outcome == verdict_t::unknown);
        CHECK(load_trace(root / "trace").observation(2).cas == "lost");
    }
    else {
        auto result = retry();
        CHECK(result.attempted && result.outcome == verdict_t::ok);
    }
    CHECK(!retry().attempted);
    CHECK(reconcile(store, binding, *journal, our_op, 1).outcome == verdict_t::ok);
    auto trace = load_trace(root / "trace");
    CHECK(trace.requests.size() == (race ? 4u : 3u));
    const auto &original = trace.ref_request(1);
    const auto &resent   = trace.ref_request(2);
    CHECK(original.branch == resent.branch && original.body == resent.body);
    CHECK(std::get<if_match_t>(resent.cond).expected_token == prior.version_token);
    CHECK(std::get<if_match_t>(original.cond).expected_token == prior.version_token);

    auto fork    = prepare_create_ref("fork", tip);
    auto sibling = prepare_create_ref("fork", tip);
    CHECK(fork && sibling && journal->persist({6}, publication_kind_t::fork, *fork, {}));
    CHECK(journal->persist({7}, publication_kind_t::fork, *sibling, {}));
    CHECK(reconcile(store, binding, *journal, {6}, 0).retryable);
    CHECK(retry_exact(store, binding, *journal, {6}).outcome == verdict_t::ok);
    CHECK(reconcile(store, binding, *journal, {6}, 0).outcome == verdict_t::ok);
    CHECK(reconcile(store, binding, *journal, {7}, 0).outcome == verdict_t::lost);
    CHECK(!retry_exact(store, binding, *journal, {7}).attempted);
    CHECK(retire(store, {"other", binding.lineage}, *journal, {6}, 0).cleanup == cleanup_t::refused);
    CHECK(retire(store, binding, *journal, {6}, 0).cleanup == cleanup_t::retired);
    CHECK(retire(store, binding, *journal, {7}, 0).cleanup == cleanup_t::retired);
    CHECK(journal->load(our_op) && !journal->load({6}) && !journal->load({7}));
    trace              = load_trace(root / "trace");
    const auto &create = trace.ref_request(race ? 4 : 3);
    CHECK(create.branch == "fork" && std::ranges::equal(create.body, fork->body()));
    CHECK(std::holds_alternative<if_none_match_star_t>(create.cond));
}

void
coordinate(const char *self, std::string_view scenario)
{
    scratch_dir_t scratch("publication");
    auto          root  = scratch.lineage_root().parent_path();
    auto          prior = seed(root);
    CHECK(::mkdir((root / "journal").c_str(), 0700) == 0);
    if (scenario.starts_with("retry_"))
        return retry_case(root, prior, scenario);
    if (scenario == "hold_release")
        return hold_release(root, prior);
    bool sibling = scenario == "sibling_win";
    CHECK(sibling || scenario == "hidden_win");
    children_t children;
    children.start([&] { writer(root, prior, sibling); });
    children.wait_last();
    auto head = encode_ref(prior.head);
    CHECK(head);
    children.start([&] {
        ::execl(self, self, "recover", root.c_str(), hex_of(*head).c_str(),
                hex_of(prior.version_token).c_str(), static_cast<char *>(nullptr));
        ::_exit(127);
    });
    children.wait_last();
    check_history(root, prior, sibling);
    CHECK(read_lines(root / "verdict") == std::vector<std::string>{sibling ? "lost" : "ok"});
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        if (argc == 5 && std::string_view(argv[1]) == "recover")
            return recover(argv[2], argv[3], argv[4]);
        CHECK(argc == 2);
        coordinate(argv[0], argv[1]);
    });
}
