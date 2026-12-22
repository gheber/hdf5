// M7.6: offline qualification of S3 conditional ref publication against a loopback emulator.
//
// Real code under test: the CRT HTTP client in s3_transport.cpp (PUT with If-None-Match or If-Match, GET
// with ETag), the ref codec and the publication helpers (create_ref, advance_ref, read_ref, submit_ref).
// The server is s3_ref_emulator_t. Passing here shows that the CLIENT sends the right conditional
// requests, maps statuses to outcomes correctly and reconciles by readback. It does NOT show that live S3
// or any bucket policy has the guarantees the emulator is told to have. See
// docs/m7-writable-qualification.md.

#include <cstring>
#include <latch>
#include <thread>

#include "objstore/local_store.hpp"
#include "objstore/s3_store.hpp"
#include "objstore/store_io.hpp"
#include "recovery_oracle.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_ref_store.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using emu_t = s3_ref_emulator_t;

struct rig_t {
    scratch_dir_t                   dir;
    std::unique_ptr<local_store_t>  local;
    emu_t                           emu;
    std::unique_ptr<s3_ref_store_t> store;
    std::set<std::string>           seen_tokens;

    explicit rig_t(std::string_view name, emu_t::tokens_t t = emu_t::tokens_t::unique,
                   emu_t::defect_t d = emu_t::defect_t::none, bool claim = true)
        : dir(name)
    {
        local      = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
        emu.tokens = t;
        emu.defect = d;
        emu.start();
        store = std::make_unique<s3_ref_store_t>(emu.port, *local, claim);
        CHECK(store->usable());
    }
    std::unique_ptr<s3_ref_store_t>
    another()
    {
        auto s = std::make_unique<s3_ref_store_t>(emu.port, *local, true);
        CHECK(s->usable());
        return s;
    }
    sha256_t
    commit(const std::string &branch, std::optional<sha256_t> parent, id128_t *op_out = nullptr)
    {
        commit_t c;
        c.branch    = branch;
        c.op_id     = mint_id128().value();
        c.parent_id = parent;
        if (op_out)
            *op_out = c.op_id;
        auto w = write_commit(*local, c);
        CHECK(w && w->receipt.created);
        return w->id;
    }
    // Server-side truth, read directly from the emulator's state (after quiescence).
    emu_t::entry_t
    truth(const std::string &b)
    {
        return emu.peek(b);
    }
    std::vector<emu_t::observed_t>
    puts_of(const std::string &key = "lineage/refs/main")
    {
        std::lock_guard                g(emu.mu);
        std::vector<emu_t::observed_t> out;
        for (auto &o : emu.log)
            if (o.method == "PUT" && o.key == key)
                out.push_back(o);
        return out;
    }
    void
    clean_traffic()
    {
        std::lock_guard g(emu.mu);
        CHECK(emu.violations == 0);
        CHECK(emu.signed_requests == 0);
    }
};

bool
is_lost(const write_ref_result_t &r)
{
    return r.outcome == cas_outcome_t::lost && r.err == errc_t::precondition_failed &&
           r.version_token.empty();
}
bool
is_ok(const write_ref_result_t &r)
{
    return r.outcome == cas_outcome_t::ok && !r.version_token.empty();
}
bool
is_unknown(const write_ref_result_t &r)
{
    return r.outcome == cas_outcome_t::unknown && r.err == errc_t::uncertain && r.version_token.empty();
}

// The qualification probe. Every field must hold before a backend may claim non_reusable_tokens.
struct probe_t {
    bool create_exclusive = false; // Second If-None-Match: * create is refused.
    bool read_after_write = false; // A read right after a write returns that write's body and token.
    bool stale_rejected   = false; // A replace with a superseded token is refused.
    bool tokens_fresh     = false; // Rewriting earlier body bytes yields a token never seen before.
    bool aba_rejected =
        false; // After that rewrite, the token from the earlier incarnation of the bytes is refused.
    bool
    qualified() const
    {
        return create_exclusive && read_after_write && stale_rejected && tokens_fresh && aba_rejected;
    }
};

probe_t
run_probe(rig_t &r, const std::string &branch)
{
    probe_t p;
    auto   &s  = *r.store;
    auto    c1 = r.commit(branch, {}), c2 = r.commit(branch, c1), c3 = r.commit(branch, c2);

    auto created = create_ref(s, branch, c1);
    if (!is_ok(created))
        return p;
    p.create_exclusive = is_lost(create_ref(s, branch, c2));
    auto a             = read_ref(s, branch);
    if (!a)
        return p;
    const loaded_ref_t head_a = *a;
    auto               adv    = advance_ref(s, branch, head_a, c2);
    if (!is_ok(adv))
        return p;
    auto b             = read_ref(s, branch);
    p.read_after_write = b && b->version_token == adv.version_token && b->head == adv.attempted_head;
    p.stale_rejected   = is_lost(advance_ref(s, branch, head_a, c3));

    // RFC test 10: put the exact earlier bytes back, then see whether the earlier token returns.
    auto earlier = encode_ref(head_a.head);
    if (!earlier || !b)
        return p;
    auto rewrite = s.put_ref(branch, *earlier, if_match_t{b->version_token});
    if (rewrite.outcome != cas_outcome_t::ok)
        return p;
    p.tokens_fresh =
        rewrite.version_token != head_a.version_token && rewrite.version_token != b->version_token;
    p.aba_rejected = is_lost(advance_ref(s, branch, head_a, c3));
    return p;
}

void
test_conditional_create()
{
    rig_t r("m76_create");
    auto  c1 = r.commit("main", {}), c2 = r.commit("main", c1);

    auto created = create_ref(*r.store, "main", c1);
    CHECK(is_ok(created));
    // Read body and token together, and match them to the server.
    auto loaded = read_ref(*r.store, "main");
    CHECK(loaded && loaded->head == created.attempted_head && loaded->version_token == created.version_token);
    auto t = r.truth("main");
    CHECK(t.token == created.version_token && t.body.size() == k_ref_encoded_size);
    CHECK(std::memcmp(t.body.data(), encode_ref(created.attempted_head)->data(), t.body.size()) == 0);

    // A second create loses, and the stored ref is byte for byte unchanged.
    auto dup = create_ref(*r.store, "main", c2);
    CHECK(is_lost(dup));
    CHECK(r.truth("main").body == t.body && r.truth("main").token == t.token);

    // Wire evidence: the create carried If-None-Match: * and no If-Match.
    auto puts = r.puts_of();
    CHECK(puts.size() == 2);
    for (auto &o : puts)
        CHECK(o.if_none_match == "*" && o.if_match.empty() && o.body_bytes == k_ref_encoded_size);
    CHECK(puts[0].status == 200 && puts[0].applied && puts[1].status == 412 && !puts[1].applied);

    // The same failed precondition is uncertain if the response ends mid-body.
    r.emu.fault_next(emu_t::fault_t::truncated_412);
    CHECK(is_unknown(create_ref(*r.store, "main", c2)));
    puts = r.puts_of();
    CHECK(puts.size() == 3 && puts.back().status == 412 && !puts.back().applied);
    CHECK(r.truth("main").body == t.body && r.truth("main").token == t.token);

    // Missing ref and malformed requests never reach the server as ref writes.
    CHECK(!r.store->get_ref("absent") && r.store->get_ref("absent").error().code == errc_t::not_found);
    const auto before = r.puts_of().size();
    CHECK(r.store->put_ref("main", {}, if_none_match_star_t{}).outcome == cas_outcome_t::failed_pre_cas);
    CHECK(r.store->put_ref("main", encode_ref(created.attempted_head).value(), if_match_t{""}).outcome ==
          cas_outcome_t::failed_pre_cas);
    CHECK(r.puts_of().size() == before);
    r.emu.stop();
    r.clean_traffic();
}

void
test_competing_replace()
{
    rig_t r("m76_compete");
    auto  c0 = r.commit("main", {});
    auto  g  = create_ref(*r.store, "main", c0);
    CHECK(is_ok(g));
    loaded_ref_t cur{g.attempted_head, g.version_token};
    auto         sa = r.another(), sb = r.another();
    sha256_t     tip = c0;

    for (std::size_t round = 0; round < 6; ++round) {
        auto               a = r.commit("main", tip), b = r.commit("main", tip);
        write_ref_result_t ra, rb;
        std::latch         go(2);
        std::thread        ta([&] {
            go.arrive_and_wait();
            ra = advance_ref(*sa, "main", cur, a);
        });
        std::thread        tb([&] {
            go.arrive_and_wait();
            rb = advance_ref(*sb, "main", cur, b);
        });
        ta.join();
        tb.join();
        // Exactly one winner; the loser gets a definite first-send 412, never ok.
        CHECK(is_ok(ra) != is_ok(rb));
        const auto &win  = is_ok(ra) ? ra : rb;
        const auto &lose = is_ok(ra) ? rb : ra;
        CHECK(is_lost(lose));
        auto back = read_ref(*r.store, "main");
        CHECK(back && back->head == win.attempted_head && back->version_token == win.version_token);
        CHECK(back->head.incarnation == cur.head.incarnation && back->head.generation != cur.head.generation);
        auto t = r.truth("main");
        CHECK(t.token == win.version_token);
        CHECK(win.attempted_head.tip_commit_id == (is_ok(ra) ? a : b));
        auto puts = r.puts_of();
        CHECK(puts.size() == 1 + 2 * (round + 1));
        const auto &first  = puts[1 + 2 * round];
        const auto &second = puts[2 + 2 * round];
        CHECK(first.if_match == cur.version_token && second.if_match == cur.version_token);
        CHECK(first.if_none_match.empty() && second.if_none_match.empty());
        CHECK(first.applied != second.applied);
        cur = *back;
        tip = back->head.tip_commit_id;
    }
    r.emu.stop();
    r.clean_traffic();
}

void
test_stale_and_aba()
{
    {
        rig_t r("m76_aba_unique");
        auto  p = run_probe(r, "main");
        CHECK(p.qualified());
        r.emu.stop();
        r.clean_traffic();
    }
    {
        // Content-derived tokens (an ETag of the body) come back when earlier bytes are rewritten. The
        // stale writer then wins an ABA replace, and the probe must say so.
        rig_t r("m76_aba_content", emu_t::tokens_t::content, emu_t::defect_t::none, false);
        auto  p = run_probe(r, "main");
        CHECK(p.create_exclusive && p.read_after_write && p.stale_rejected);
        CHECK(!p.tokens_fresh && !p.aba_rejected && !p.qualified());
        CHECK(!r.store->capabilities().non_reusable_tokens); // The caller conveys the probe verdict.
        r.emu.stop();
    }
}

void
test_lost_reply_and_reconcile()
{
    using oracle::verdict_t;
    rig_t r("m76_lost");
    auto  c0 = r.commit("main", {});
    auto  g  = create_ref(*r.store, "main", c0);
    CHECK(is_ok(g));
    const loaded_ref_t       prior{g.attempted_head, g.version_token};
    oracle::read_only_view_t view(*r.store);

    // 1. Request dropped before the server applies it. Readback shows the prior head; an exact retry works.
    {
        id128_t op;
        auto    tip = r.commit("main", c0, &op);
        auto    req = prepare_advance_ref("main", prior, tip);
        CHECK(req);
        r.emu.fault_next(emu_t::fault_t::drop_before_apply);
        auto first = submit_ref(*r.store, *req);
        CHECK(is_unknown(first));
        auto now = read_ref(*r.store, "main");
        CHECK(now && now->head == prior.head && now->version_token == prior.version_token);
        CHECK(oracle::decide(view, {"main", op, prior}, 8) == verdict_t::unknown);
        auto retry = submit_ref(*r.store, *req); // Identical body and token.
        CHECK(is_ok(retry) && retry.attempted_head == req->head());
        auto puts = r.puts_of();
        CHECK(puts[puts.size() - 1].body == puts[puts.size() - 2].body);
        CHECK(puts[puts.size() - 2].applied == false && puts[puts.size() - 1].applied);
    }
    auto               afterwards = read_ref(*r.store, "main").value();
    const loaded_ref_t base       = afterwards;

    // 2. The server applies the write and the reply is lost. The client must say unknown, never ok or lost.
    id128_t op2;
    auto    tip2 = r.commit("main", base.head.tip_commit_id, &op2);
    auto    req2 = prepare_advance_ref("main", base, tip2);
    CHECK(req2);
    r.emu.fault_next(emu_t::fault_t::drop_reply_after_apply);
    auto lost_reply = submit_ref(*r.store, *req2);
    CHECK(is_unknown(lost_reply));
    CHECK(r.puts_of().back().applied && r.puts_of().back().status == 0);
    auto landed = read_ref(*r.store, "main");
    CHECK(landed && landed->head == req2->head());
    CHECK(oracle::decide(view, {"main", op2, base}, 8) == verdict_t::ok);

    // 2b. A sibling advances afterwards. Ancestry walk still proves our commit landed.
    auto sibling_tip = r.commit("main", landed->head.tip_commit_id);
    auto sib         = advance_ref(*r.store, "main", *landed, sibling_tip);
    CHECK(is_ok(sib));
    CHECK(oracle::decide(view, {"main", op2, base}, 8) == verdict_t::ok);
    CHECK(oracle::decide(view, {"main", op2, base}, 1) == verdict_t::unknown); // Walk bound reached.

    // 2c. A blind resend of the landed request carries a stale token. The raw store call reports a
    // first-send style 412, but after a possible retransmission that status must be treated as unknown and
    // reconciled by readback, which proves our own write landed.
    auto resend = submit_ref(*r.store, *req2);
    CHECK(is_lost(resend));
    CHECK(oracle::decide(view, {"main", op2, base}, 8) == verdict_t::ok);

    // 3. HTTP 409 and 503 are unknown and the server applied nothing.
    for (auto fault : {emu_t::fault_t::status_409, emu_t::fault_t::status_503}) {
        auto    cur = read_ref(*r.store, "main").value();
        id128_t op;
        auto    tip = r.commit("main", cur.head.tip_commit_id, &op);
        r.emu.fault_next(fault);
        auto res = advance_ref(*r.store, "main", cur, tip);
        CHECK(is_unknown(res));
        auto same = read_ref(*r.store, "main");
        CHECK(same && same->head == cur.head && same->version_token == cur.version_token);
        CHECK(oracle::decide(view, {"main", op, cur}, 8) == verdict_t::unknown);
    }

    // 4. A competing writer wins while our reply is lost: reconcile says lost, not ok.
    {
        auto    cur = read_ref(*r.store, "main").value();
        id128_t mine;
        auto    ours   = r.commit("main", cur.head.tip_commit_id, &mine);
        auto    theirs = r.commit("main", cur.head.tip_commit_id);
        auto    req    = prepare_advance_ref("main", cur, ours);
        r.emu.fault_next(emu_t::fault_t::drop_before_apply);
        CHECK(is_unknown(submit_ref(*r.store, *req)));
        CHECK(is_ok(advance_ref(*r.store, "main", cur, theirs)));
        CHECK(oracle::decide(view, {"main", mine, cur}, 8) == verdict_t::lost);
        // Exact retry now gets a definite 412 and the ref still names the other writer.
        CHECK(is_lost(submit_ref(*r.store, *req)));
        CHECK(read_ref(*r.store, "main")->head.tip_commit_id == theirs);
    }
    CHECK(view.writes == 0); // Reconciliation by readback wrote nothing.

    // 5. Branch creation with a lost reply: readback by incarnation says whose create it was.
    {
        auto c  = r.commit("feat", {});
        auto rq = prepare_create_ref("feat", c);
        CHECK(rq);
        r.emu.fault_next(emu_t::fault_t::drop_reply_after_apply);
        CHECK(is_unknown(submit_ref(*r.store, *rq)));
        auto now = read_ref(*r.store, "feat");
        CHECK(now && now->head.incarnation == rq->head().incarnation); // Ours: ok.
        auto rival = r.another();
        auto other = prepare_create_ref("feat", c);
        CHECK(is_lost(submit_ref(*rival, *other)));
        CHECK(read_ref(*r.store, "feat")->head.incarnation != other->head().incarnation); // Not theirs: lost.
    }
    r.emu.stop();
    r.clean_traffic();
}

void
test_negative_controls()
{
    // A backend that ignores If-Match lets a stale writer win.
    {
        rig_t r("m76_neg_ifmatch", emu_t::tokens_t::unique, emu_t::defect_t::ignore_if_match, true);
        auto  p = run_probe(r, "main");
        CHECK(p.create_exclusive && !p.stale_rejected && !p.aba_rejected && !p.qualified());
        r.emu.stop();
    }
    // A backend that ignores If-None-Match: * lets a second creator overwrite.
    {
        rig_t r("m76_neg_ifnone", emu_t::tokens_t::unique, emu_t::defect_t::ignore_if_none_match, true);
        auto  p = run_probe(r, "main");
        CHECK(!p.create_exclusive && !p.qualified());
        r.emu.stop();
    }
    // A backend with stale reads after a write violates read-after-write.
    {
        rig_t r("m76_neg_stale", emu_t::tokens_t::unique, emu_t::defect_t::stale_read, true);
        auto  p = run_probe(r, "main");
        CHECK(!p.read_after_write && !p.qualified());
        r.emu.stop();
    }
    // Two writers with the same token against a broken server: both report ok, the oracle sees two winners.
    {
        rig_t        r("m76_neg_race", emu_t::tokens_t::unique, emu_t::defect_t::ignore_if_match, true);
        auto         c0 = r.commit("main", {});
        auto         g  = create_ref(*r.store, "main", c0);
        loaded_ref_t cur{g.attempted_head, g.version_token};
        auto         a = r.commit("main", c0), b = r.commit("main", c0);
        CHECK(is_ok(advance_ref(*r.store, "main", cur, a)));
        CHECK(is_ok(advance_ref(*r.store, "main", cur, b))); // Never acceptable on a qualified backend.
        r.emu.stop();
    }
    // The qualifier also needs the harness itself to be honest: a fault that changes nothing must leave
    // the server untouched, so a "lost reply" that still mutated would be caught here.
    {
        rig_t        r("m76_neg_fault", emu_t::tokens_t::unique);
        auto         c0 = r.commit("main", {});
        auto         g  = create_ref(*r.store, "main", c0);
        loaded_ref_t cur{g.attempted_head, g.version_token};
        auto         before = r.truth("main");
        r.emu.fault_next(emu_t::fault_t::status_503);
        CHECK(is_unknown(advance_ref(*r.store, "main", cur, r.commit("main", c0))));
        CHECK(r.truth("main").body == before.body && r.truth("main").token == before.token);
        r.emu.stop();
    }
}

void
test_production_stays_read_only()
{
    rig_t             r("m76_readonly");
    s3_store_config_t cfg;
    cfg.bucket        = "bucket";
    cfg.region        = "us-west-2";
    cfg.loopback_port = r.emu.port;
    auto s3           = s3_store_t::open(cfg).value();
    CHECK(!s3->capabilities().writable_refs && !s3->capabilities().non_reusable_tokens);
    auto put = s3->put_ref("main", std::vector<std::byte>(80), if_none_match_star_t{});
    CHECK(put.outcome == cas_outcome_t::failed_pre_cas && put.err == errc_t::unsupported);
    CHECK(!s3->get_ref("main") && s3->get_ref("main").error().code == errc_t::unsupported);
    CHECK(!s3->put_immutable(immutable_kind_t::commit, std::string(64, 'a'), std::vector<std::byte>(4)));
    r.emu.stop();
    std::lock_guard g(r.emu.mu);
    CHECK(r.emu.log.empty()); // Not one request reached the server.
}

} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 2);
        const std::string_view which = argv[1];
        if (which == "create")
            test_conditional_create();
        else if (which == "compete")
            test_competing_replace();
        else if (which == "aba")
            test_stale_and_aba();
        else if (which == "lost_reply")
            test_lost_reply_and_reconcile();
        else if (which == "negative")
            test_negative_controls();
        else if (which == "read_only")
            test_production_stays_read_only();
        else
            CHECK(false);
    });
}
