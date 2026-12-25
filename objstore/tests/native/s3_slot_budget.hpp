#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace slot_budget {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;
using access_t = m7_s3::slot_access_t;
using run_t    = m7_s3::live_write_config_t;

struct trace_slice_t {
    std::vector<server_t::observed_t> entries;
    std::size_t                       gets = 0, puts = 0, status_503 = 0;

    std::size_t
    count(std::string_view method, std::string_view key, int status = -1) const
    {
        return static_cast<std::size_t>(std::ranges::count_if(entries, [&](const auto &r) {
            return r.method == method && r.key == key && (status < 0 || r.status == status);
        }));
    }
};

inline std::size_t
log_cursor(server_t &server)
{
    std::lock_guard lock(server.mu);
    return server.log.size();
}

inline trace_slice_t
slice_trace(server_t &server, std::size_t from)
{
    trace_slice_t out;
    {
        std::lock_guard lock(server.mu);
        CHECK(from <= server.log.size());
        out.entries.assign(server.log.begin() + static_cast<std::ptrdiff_t>(from), server.log.end());
    }
    for (const auto &r : out.entries) {
        if (r.method == "GET")
            ++out.gets;
        else if (r.method == "PUT")
            ++out.puts;
        if (r.status == 503)
            ++out.status_503;
    }
    return out;
}

inline bool
has_object(server_t &server, const std::string &key)
{
    std::lock_guard lock(server.mu);
    return server.objects.contains(key);
}

inline void
exercise(server_t &server, const run_t &run)
{
    using namespace std::chrono;
    CHECK(run.max_requests == 4096 && run.max_retries == 2 && run.timeout_ms == 60000);

    const auto identity    = format_hex32(mint_id128().value());
    const auto root        = server.run_prefix;
    const auto slots_main  = root + "lineage/slots/main/";
    const auto slots_empty = root + "lineage/slots/empty/";

    // 1. Zero limits refuse open before any wire traffic; admission shares max_requests and never replays
    // PUT.
    {
        auto zero_req         = run;
        zero_req.max_requests = 0;
        CHECK(!s3_slot_store_t::loopback(zero_req, access_t::provision, identity));
        auto zero_ms       = run;
        zero_ms.timeout_ms = 0;
        CHECK(!s3_slot_store_t::loopback(zero_ms, access_t::provision, identity));
        CHECK(log_cursor(server) == 0);

        auto one_req         = run;
        one_req.max_requests = 1;
        CHECK(!s3_slot_store_t::loopback(one_req, access_t::provision, identity));
        const auto cut_open = slice_trace(server, 0);
        CHECK(cut_open.entries.size() == 1 && cut_open.gets == 1 && cut_open.puts == 0);
        CHECK(cut_open.count("GET", root + "_contract", 200) == 1 && !has_object(server, root + "_reserved"));

        const auto before_res = log_cursor(server);
        server.fault_next(server_t::fault_t::status_503, root + "_reserved");
        CHECK(!s3_slot_store_t::loopback(run, access_t::provision, identity));
        const auto res_503 = slice_trace(server, before_res);
        CHECK(res_503.gets == 1 && res_503.puts == 1 && res_503.status_503 == 1);
        CHECK(res_503.count("PUT", root + "_reserved", 503) == 1 && !has_object(server, root + "_reserved"));
    }

    // Seed three committed slots on "main" (genesis + initial dataset + hyperslab update); "empty" stays at
    // 0.
    std::string base, updated;
    {
        auto       setup      = slot_restart::journal_dir();
        const auto before_adm = log_cursor(server);
        server.fault_get_503(2, root + "_contract");
        base               = slot_restart::provision(run, identity, setup.c_str());
        const auto adm_503 = slice_trace(server, before_adm);
        CHECK(adm_503.count("GET", root + "_contract", 503) == 2);

        os_store_t writer;
        writer.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
        CHECK(writer.backend);
        CHECK(os_store_bind_journal(&writer, setup.c_str(), slot_namespace(run).c_str(), identity.c_str()) ==
              OS_OK);
        updated = access_file(writer, "main", true, true, -42);
        CHECK(updated != base && !writer.users);
        for (const auto &intent : writer.journal->scan().intents)
            CHECK(retire(*writer.backend, writer.journal->binding(), *writer.journal, intent.op, 8).cleanup ==
                  cleanup_t::retired);
        writer.journal.reset();
        CHECK(::rmdir(setup.c_str()) == 0);
    }
    const auto slot3_token = slot_namespace(run) + "/lineage/slots/main/3";
    ref_head_t candidate_head{};
    candidate_head.incarnation.fill(7);
    candidate_head.generation.fill(8);
    candidate_head.tip_commit_id.fill(9);
    const auto candidate_ref = encode_ref(candidate_head).value();

    // 2. Transient 503 within max_retries=2 recovers on existing slot, terminal 404 probe, and empty branch.
    auto store = s3_slot_store_t::loopback(run, access_t::attach, identity);
    CHECK(store);
    {
        auto mark = log_cursor(server);
        server.fault_get_503(2, slots_main + "2");
        const auto head = store->get_ref("main");
        const auto tr   = slice_trace(server, mark);
        CHECK(head && tip(head->body) == updated && head->version_token == slot3_token);
        CHECK(tr.gets == 6 && tr.puts == 0 && tr.status_503 == 2);
        CHECK(tr.count("GET", slots_main + "2", 503) == 2 && tr.count("GET", slots_main + "2", 200) == 1);
        CHECK(tr.count("GET", slots_main + "4", 404) == 1);

        mark = log_cursor(server);
        server.fault_get_503(2, slots_main + "4");
        os_store_t reader;
        reader.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
        CHECK(reader.backend);
        CHECK(access_file(reader, "main", false, true, 0, -42) == updated && !reader.users);
        const auto vfd_tr = slice_trace(server, mark);
        CHECK(vfd_tr.puts == 0 && vfd_tr.count("GET", slots_main + "4", 503) == 2 &&
              vfd_tr.count("GET", slots_main + "4", 404) == 1);

        mark = log_cursor(server);
        server.fault_get_503(2, slots_empty + "1");
        const auto absent = store->get_ref("empty");
        const auto emp_tr = slice_trace(server, mark);
        CHECK(!absent && absent.error().code == errc_t::not_found);
        CHECK(emp_tr.gets == 3 && emp_tr.puts == 0 && emp_tr.count("GET", slots_empty + "1", 503) == 2 &&
              emp_tr.count("GET", slots_empty + "1", 404) == 1);

        auto no_retry        = run;
        no_retry.max_retries = 0;
        auto s0              = s3_slot_store_t::loopback(no_retry, access_t::attach, identity);
        CHECK(s0);
        mark = log_cursor(server);
        server.fault_get_503(1, slots_main + "2");
        const auto r0    = s0->get_ref("main");
        const auto r0_tr = slice_trace(server, mark);
        CHECK(!r0 && r0.error().code == errc_t::io_error);
        CHECK(r0_tr.gets == 2 && r0_tr.puts == 0 && r0_tr.count("GET", slots_main + "2", 503) == 1 &&
              r0_tr.count("GET", slots_main + "3") == 0);
    }

    // 3. Persistent 503 exhausts retries and is never treated as slot absence.
    {
        auto mark = log_cursor(server);
        server.fault_get_503(10, slots_main + "2");
        const auto mid    = store->get_ref("main");
        const auto mid_tr = slice_trace(server, mark);
        server.fault_get_503(0);
        CHECK(!mid && mid.error().code == errc_t::io_error);
        CHECK(mid_tr.gets == 4 && mid_tr.puts == 0 && mid_tr.status_503 == 3);
        CHECK(mid_tr.count("GET", slots_main + "1", 200) == 1 &&
              mid_tr.count("GET", slots_main + "2", 503) == 3 && mid_tr.count("GET", slots_main + "3") == 0);

        mark = log_cursor(server);
        server.fault_get_503(10, slots_main + "4");
        const auto tail_get = store->get_ref("main");
        const auto tail_put = store->put_ref("main", candidate_ref, if_match_t{slot3_token});
        const auto tail_tr  = slice_trace(server, mark);
        server.fault_get_503(0);
        CHECK(!tail_get && tail_get.error().code == errc_t::io_error);
        CHECK(tail_put.outcome == cas_outcome_t::failed_pre_cas && tail_put.err == errc_t::io_error);
        CHECK(tail_tr.gets == 12 && tail_tr.puts == 0 && tail_tr.status_503 == 6);
        CHECK(tail_tr.count("GET", slots_main + "4", 503) == 6 && !has_object(server, slots_main + "4"));

        mark = log_cursor(server);
        server.fault_get_503(10, slots_empty + "1");
        const auto empty_get = store->get_ref("empty");
        const auto empty_put = store->put_ref("empty", candidate_ref, if_none_match_star_t{});
        const auto empty_tr  = slice_trace(server, mark);
        server.fault_get_503(0);
        CHECK(!empty_get && empty_get.error().code == errc_t::io_error);
        CHECK(empty_put.outcome == cas_outcome_t::failed_pre_cas && empty_put.err == errc_t::io_error);
        CHECK(empty_tr.gets == 6 && empty_tr.puts == 0 && empty_tr.status_503 == 6);
        CHECK(!has_object(server, slots_empty + "1"));
    }

    // 4. Client max_requests budget cut mid-discovery and on terminal probe (never treated as absence).
    {
        // 2 requests cover attach admission (_contract + _reserved), leaving 0 for slot 1 of "empty".
        auto mark         = log_cursor(server);
        auto cfg2         = run;
        cfg2.max_requests = 2;
        auto b2           = s3_slot_store_t::loopback(cfg2, access_t::attach, identity);
        CHECK(b2);
        const auto b2_get = b2->get_ref("empty");
        const auto b2_put = b2->put_ref("empty", candidate_ref, if_none_match_star_t{});
        const auto b2_tr  = slice_trace(server, mark);
        CHECK(!b2_get && b2_get.error().code == errc_t::io_error);
        CHECK(b2_put.outcome == cas_outcome_t::failed_pre_cas && b2_put.err == errc_t::io_error);
        CHECK(b2_tr.gets == 2 && b2_tr.puts == 0 && b2_tr.count("GET", slots_empty + "1") == 0);
        CHECK(!has_object(server, slots_empty + "1"));

        // 4 requests: 2 admission + main/1 + main/2, cut mid-discovery before main/3.
        mark              = log_cursor(server);
        auto cfg4         = run;
        cfg4.max_requests = 4;
        os_store_t b4;
        b4.backend = s3_slot_store_t::loopback(cfg4, access_t::attach, identity);
        CHECK(b4.backend);
        os_txn_t *txn = nullptr;
        CHECK(os_begin(&b4, OS_BRANCH, "main", nullptr, "native.h5", 1, &txn) == OS_ERROR && !txn);
        const auto b4_tr = slice_trace(server, mark);
        CHECK(b4_tr.gets == 4 && b4_tr.puts == 0);
        CHECK(b4_tr.count("GET", slots_main + "1", 200) == 1 &&
              b4_tr.count("GET", slots_main + "2", 200) == 1 && b4_tr.count("GET", slots_main + "3") == 0);

        // 5 requests: 2 admission + main/1..3 (all 200), cut right before terminal 404 probe main/4.
        mark              = log_cursor(server);
        auto cfg5         = run;
        cfg5.max_requests = 5;
        auto b5_get_s     = s3_slot_store_t::loopback(cfg5, access_t::attach, identity);
        auto b5_put_s     = s3_slot_store_t::loopback(cfg5, access_t::attach, identity);
        CHECK(b5_get_s && b5_put_s);
        const auto b5_get = b5_get_s->get_ref("main");
        const auto b5_put = b5_put_s->put_ref("main", candidate_ref, if_match_t{slot3_token});
        const auto b5_tr  = slice_trace(server, mark);
        CHECK(!b5_get && b5_get.error().code == errc_t::io_error);
        CHECK(b5_put.outcome == cas_outcome_t::failed_pre_cas && b5_put.err == errc_t::io_error);
        CHECK(b5_tr.gets == 10 && b5_tr.puts == 0 && b5_tr.count("GET", slots_main + "4") == 0);
        CHECK(!has_object(server, slots_main + "4"));

        // 6 requests: exact budget succeeds without 503, but 1 transient retry consumes budget before main/4.
        mark              = log_cursor(server);
        auto cfg6         = run;
        cfg6.max_requests = 6;
        auto b6_ok        = s3_slot_store_t::loopback(cfg6, access_t::attach, identity);
        CHECK(b6_ok);
        const auto ok6   = b6_ok->get_ref("main");
        const auto next6 = b6_ok->get_ref("main");
        const auto ok_tr = slice_trace(server, mark);
        CHECK(ok6 && tip(ok6->body) == updated && !next6 && next6.error().code == errc_t::io_error);
        CHECK(ok_tr.gets == 6 && ok_tr.puts == 0 && ok_tr.count("GET", slots_main + "4", 404) == 1);

        mark = log_cursor(server);
        server.fault_get_503(1, slots_main + "2");
        auto b6_retry = s3_slot_store_t::loopback(cfg6, access_t::attach, identity);
        CHECK(b6_retry);
        const auto cut6   = b6_retry->get_ref("main");
        const auto cut_tr = slice_trace(server, mark);
        CHECK(!cut6 && cut6.error().code == errc_t::io_error);
        CHECK(cut_tr.gets == 6 && cut_tr.puts == 0 && cut_tr.status_503 == 1);
        CHECK(cut_tr.count("GET", slots_main + "2", 503) == 1 &&
              cut_tr.count("GET", slots_main + "2", 200) == 1 && cut_tr.count("GET", slots_main + "4") == 0);
    }

    // 5. Stall beyond whole-client deadline returns in bounded time without retrying or replaying PUT.
    {
        constexpr auto stall_hold = milliseconds(5000);
        auto           dl_cfg     = run;
        dl_cfg.timeout_ms         = 300;

        auto mark = log_cursor(server);
        server.arm_stall(stall_hold, "GET", slots_main + "2", 4);
        const auto t0            = steady_clock::now();
        auto       stalled_get_s = s3_slot_store_t::loopback(dl_cfg, access_t::attach, identity);
        CHECK(stalled_get_s);
        const auto stalled_get = stalled_get_s->get_ref("main");
        const auto elapsed_get = duration_cast<milliseconds>(steady_clock::now() - t0);
        server.arm_stall(milliseconds(0));
        const auto get_tr = slice_trace(server, mark);
        CHECK(!stalled_get && stalled_get.error().code == errc_t::io_error);
        CHECK(elapsed_get >= milliseconds(250) && elapsed_get < milliseconds(2500));
        CHECK(get_tr.gets == 4 && get_tr.puts == 0 && get_tr.count("GET", slots_main + "2", 0) == 1);

        // Whole-client lifetime has expired: later operations fail locally with 0 wire traffic.
        mark                     = log_cursor(server);
        const auto expired_empty = stalled_get_s->get_ref("empty");
        const auto expired_put   = stalled_get_s->put_ref("empty", candidate_ref, if_none_match_star_t{});
        const auto expired_tr    = slice_trace(server, mark);
        CHECK(!expired_empty && expired_empty.error().code == errc_t::io_error);
        CHECK(expired_put.outcome == cas_outcome_t::failed_pre_cas && expired_put.err == errc_t::io_error);
        CHECK(expired_tr.entries.empty());

        mark = log_cursor(server);
        server.arm_stall(stall_hold, "PUT", slots_main + "4", 4);
        const auto t1            = steady_clock::now();
        auto       stalled_put_s = s3_slot_store_t::loopback(dl_cfg, access_t::attach, identity);
        CHECK(stalled_put_s);
        const auto stalled_put = stalled_put_s->put_ref("main", candidate_ref, if_match_t{slot3_token});
        const auto elapsed_put = duration_cast<milliseconds>(steady_clock::now() - t1);
        server.arm_stall(milliseconds(0));
        const auto put_tr = slice_trace(server, mark);
        CHECK(stalled_put.outcome == cas_outcome_t::unknown && stalled_put.err == errc_t::uncertain);
        CHECK(elapsed_put >= milliseconds(250) && elapsed_put < milliseconds(2500));
        CHECK(put_tr.gets == 6 && put_tr.puts == 1 && put_tr.count("PUT", slots_main + "4", 0) == 1);
        CHECK(!has_object(server, slots_main + "4"));
    }

    // 6. No PUT replay on immutable or native slot publish 503; exhausted recovery never assumes absence.
    {
        const std::array<std::byte, 4> raw{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        const auto                     raw_hex  = sha256_hex(raw).value();
        const auto                     pack_key = root + "lineage/packs/" + raw_hex;
        auto                           mark     = log_cursor(server);
        server.fault_next(server_t::fault_t::status_503, pack_key);
        const auto up    = store->put_immutable(immutable_kind_t::pack, raw_hex, raw);
        const auto up_tr = slice_trace(server, mark);
        CHECK(!up && up.error().code == errc_t::io_error);
        CHECK(up_tr.puts == 1 && up_tr.gets == 0 && up_tr.count("PUT", pack_key, 503) == 1);
        CHECK(!has_object(server, pack_key));

        auto      j_dir = slot_restart::journal_dir();
        os_info_t info{};
        {
            os_store_t pub;
            pub.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
            CHECK(pub.backend);
            CHECK(os_store_bind_journal(&pub, j_dir.c_str(), slot_namespace(run).c_str(), identity.c_str()) ==
                  OS_OK);
            auto *txn = closed_file(pub, "main", true, true, -77);
            CHECK(os_decide(txn, 1) == OS_OK);
            mark = log_cursor(server);
            server.fault_next(server_t::fault_t::status_503, slots_main + "4");
            CHECK(os_publish(txn) == OS_UNKNOWN);
            CHECK(os_info(txn, &info) == OS_OK && info.state == OS_UNRESOLVED);
            CHECK(os_detach(txn) == OS_OK && os_free(&txn) == OS_OK && !pub.users);
            const auto pub_tr = slice_trace(server, mark);
            CHECK(pub_tr.count("PUT", slots_main + "4") == 1 &&
                  pub_tr.count("PUT", slots_main + "4", 503) == 1);
            CHECK(!has_object(server, slots_main + "4"));
        }

        const journal_binding_t binding{slot_namespace(run), parse_hex32(identity).value()};
        {
            auto       j_log = local_journal_t::open(j_dir, binding).value();
            const auto scan  = j_log->scan();
            CHECK(scan.complete() && scan.intents.size() == 1);
            const auto op = scan.intents.front().op;

            auto cfg5         = run;
            cfg5.max_requests = 5;
            auto rec_a        = s3_slot_store_t::loopback(cfg5, access_t::attach, identity);
            auto rec_b        = s3_slot_store_t::loopback(cfg5, access_t::attach, identity);
            auto rec_c        = s3_slot_store_t::loopback(cfg5, access_t::attach, identity);
            CHECK(rec_a && rec_b && rec_c);
            mark             = log_cursor(server);
            const auto cut_p = reconcile(*rec_a, binding, *j_log, op, 8);
            CHECK(cut_p.outcome == recovery_outcome_t::unknown && !cut_p.retryable && !cut_p.attempted &&
                  !cut_p.backend_violation);
            CHECK(!retry_exact(*rec_b, binding, *j_log, op).attempted);
            CHECK(retire(*rec_c, binding, *j_log, op, 8).cleanup == cleanup_t::refused);
            const auto cut_rec_tr = slice_trace(server, mark);
            CHECK(cut_rec_tr.puts == 0 && cut_rec_tr.count("GET", slots_main + "4") == 0);

            mark = log_cursor(server);
            server.fault_get_503(30, slots_main + "4");
            const auto p503 = reconcile(*store, binding, *j_log, op, 8);
            CHECK(p503.outcome == recovery_outcome_t::unknown && !p503.retryable && !p503.attempted &&
                  !p503.backend_violation);
            CHECK(!retry_exact(*store, binding, *j_log, op).attempted);
            CHECK(retire(*store, binding, *j_log, op, 8).cleanup == cleanup_t::refused);
            server.fault_get_503(0);
            const auto p503_tr = slice_trace(server, mark);
            CHECK(p503_tr.puts == 0 && j_log->load(op).has_value() && !has_object(server, slots_main + "4"));

            const auto ready = reconcile(*store, binding, *j_log, op, 8);
            CHECK(ready.outcome == recovery_outcome_t::unknown && ready.retryable);
            const auto retried = retry_exact(*store, binding, *j_log, op);
            CHECK(retried.attempted && retried.outcome == recovery_outcome_t::ok);
            CHECK(retire(*store, binding, *j_log, op, 8).cleanup == cleanup_t::retired);
            CHECK(j_log->scan().intents.empty());
        }
        CHECK(::rmdir(j_dir.c_str()) == 0);

        os_store_t final_reader;
        final_reader.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
        CHECK(final_reader.backend);
        CHECK(access_file(final_reader, "main", false, true, 0, -77) == info.attempted &&
              !final_reader.users);
    }

    server.stop();
}

} // namespace slot_budget
