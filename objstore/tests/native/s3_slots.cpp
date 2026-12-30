// M7.8d: the manual executable and the loopback CTests share the same slot protocol.
#include <barrier>
#include <chrono>
#include <future>
#include <iostream>
#include <spawn.h>
#include <sys/wait.h>

#include "../../bench/s3_http_telemetry.hpp"
#include "s3_publish_fixture.hpp"
#include "s3_slot_store.hpp"
#ifndef OBJSTORE_LIVE_S3_SLOTS
#include "s3_ref_emulator.hpp"
#include "s3_slot_restart.hpp"
#include "s3_slot_protected.hpp"
#include "s3_slot_budget.hpp"
#include "s3_slot_bounded.hpp"
#include "s3_slot_discovery.hpp"
#include "s3_slot_native.hpp"
#include "s3_slot_readback.hpp"
#endif

namespace {
using namespace objstore;
using namespace objstore_test;
using m7_s3::live_write_config_t;

std::string
new_prefix()
{
    using namespace std::chrono;
    const auto stamp = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
    return "experiments/publish/" + std::to_string(stamp.count());
}

void
bind(os_store_t &store, const live_write_config_t &run, const char *journal)
{
    // Each run has one lineage. The namespace must also match on journal reopen.
    CHECK(os_store_bind_journal(&store, journal, slot_namespace(run).c_str(),
                                "00000000000000000000000000000001") == OS_OK);
}

// Pin after checked close, but do not open HDF5 until the branch has advanced.
void
verify_old_pin(os_txn_t *reader, const std::string &base)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS), file = -1;
    CHECK(H5Pset_fapl_objstore(fapl, reader) >= 0 && os_open(reader, fapl, &file) == OS_OK);
    CHECK(H5Pclose(fapl) >= 0);
    hid_t    dataset = H5Dopen2(file, "values", H5P_DEFAULT);
    values_t values{};
    CHECK(dataset >= 0 &&
          H5Dread(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
    for (size_t i = 0; i < values.size(); ++i)
        CHECK(values[i] == int(i) + 1);
    CHECK(H5Dclose(dataset) >= 0 && os_close(reader) == OS_OK && base == reader->info.pin);
    CHECK(os_abort(reader) == OS_OK && os_free(&reader) == OS_OK);
}

void
m87(live_write_config_t run)
{
    CHECK(run.allow_write && m7_s3::valid_run(run));
    std::string journal = std::string(OBJSTORE_TEST_DIR) + "/m87-journal-XXXXXX";
    CHECK(::mkdtemp(journal.data()));
    std::printf("M8.7 bucket=%s region=%s prefix=%s (retained) journal=%s max_dispatch=2048\n",
                run.bucket.c_str(), run.region.c_str(), run.prefix.c_str(), journal.c_str());

    // One admission budget across both transport copies, including reservation and read-only recovery.
    objstore_bench::http_collector_t       collector(true, 2048);
    objstore_bench::http_telemetry_scope_t scope(collector);
    std::string                            base, edited;
    const auto                             report = collector.measure_phase([&] {
        {
            os_store_t store;
            store.backend = s3_slot_store_t::open(run);
            CHECK(store.backend);
            bind(store, run, journal.c_str());
            genesis_spec_t spec;
            spec.branch = "main";
            CHECK(create_genesis(*store.backend, *store.journal, spec).status == publish_status_t::published);
            base             = access_file(store, "main", true, false);
            auto     *writer = closed_file(store, "main", true, true);
            os_info_t info{};
            CHECK(os_info(writer, &info) == OS_OK && info.state == OS_CLOSED && !info.veto &&
                                              !info.first_failure && !info.attachments && !info.owns_file && base == info.pin);
            CHECK(os_publish(writer) == OS_REFUSED);
            os_txn_t *reader = nullptr;
            CHECK(os_begin(&store, OS_BRANCH, "main", nullptr, "native.h5", 1, &reader) == OS_OK);
            CHECK(base == reader->info.pin);
            std::printf("checked close: main still at base=%s\n", base.c_str());
            CHECK(os_decide(writer, 1) == OS_OK && os_publish(writer) == OS_OK);
            CHECK(os_info(writer, &info) == OS_OK && info.state == OS_PUBLISHED);
            edited = info.attempted;
            CHECK(edited != base && os_free(&writer) == OS_OK);
            std::printf("published op=%s commit=%s\n", info.operation, edited.c_str());
            verify_old_pin(reader, base);
            CHECK(access_file(store, "main", false, true) == edited && !store.users);
        }
        // Drop the writer and journal lock, not the collector. No child with a fresh budget.
        run.allow_write = false;
        os_store_t reopened;
        reopened.backend = s3_slot_store_t::open(run);
        CHECK(reopened.backend && !reopened.backend->capabilities().writable_refs);
        bind(reopened, run, journal.c_str());
        CHECK(access_file(reopened, "main", false, true) == edited);
        auto      &log  = *reopened.journal;
        const auto scan = log.scan();
        CHECK(scan.complete() && scan.intents.size() == 3);
        for (const auto &record : scan.intents) {
            const auto proof = reconcile(*reopened.backend, log.binding(), log, record.op, 2);
            CHECK(proof.outcome == recovery_outcome_t::ok && !proof.attempted && !proof.backend_violation);
            CHECK(retire(*reopened.backend, log.binding(), log, record.op, 2).cleanup == cleanup_t::retired);
        }
    });
    std::cout << objstore_bench::k_http_csv_header << '\n';
    report.write_csv(std::cout);
    std::cout << std::endl;
    CHECK(report.s3_put_200_calls && report.s3_get_206_calls && !report.s3_put_other_calls &&
          !report.s3_read_other_calls);
    CHECK(::rmdir(journal.c_str()) == 0);
    std::puts("M8.7 verified pinned and fresh snapshots and read-only journal recovery");
}

void
write_fixture(const live_write_config_t &run, const char *journal)
{
    CHECK(run.allow_write);
    os_store_t store;
    auto       backend = s3_slot_store_t::open(run);
    CHECK(backend && "slot reservation failed; do not reuse this prefix");
    auto &slots   = *backend;
    store.backend = std::move(backend);
    bind(store, run, journal);
    genesis_spec_t spec;
    spec.branch = "main";
    CHECK(create_genesis(slots, *store.journal, spec).status == publish_status_t::published);
    const auto original = access_file(store, "main", true, false);
    CHECK(tip(slots.get_ref("main").value().body) == original);
    os_txn_t *fork = nullptr;
    CHECK(os_begin(&store, OS_FORK, original.c_str(), "fork", nullptr, 1, &fork) == OS_OK);
    CHECK(publish(fork) == original && tip(slots.get_ref("fork").value().body) == original);

    // Serialize HDF5 calls, not the lifetime of the transactions. Both pin the same fork slot.
    auto *first  = closed_file(store, "fork", true, true);
    auto *second = closed_file(store, "fork", true, true, -99);
    CHECK(first->pin == second->pin && format_hex64(first->pin) == original);
    CHECK(os_decide(first, 1) == OS_OK && os_decide(second, 1) == OS_OK);
    slots.drop_next_ack = true;
    CHECK(os_publish(first) == OS_UNKNOWN && !slots.drop_next_ack);
    os_info_t winner{}, loser{};
    CHECK(os_info(first, &winner) == OS_OK && winner.state == OS_UNRESOLVED);
    CHECK(os_free(&first) == OS_BUSY && os_detach(first) == OS_OK && os_free(&first) == OS_OK);
    CHECK(os_publish(second) == OS_LOST);
    CHECK(os_info(second, &loser) == OS_OK && loser.state == OS_DEFEATED);
    CHECK(os_free(&second) == OS_OK && !store.users);
    CHECK(original != winner.attempted && std::string_view(winner.attempted) != loser.attempted);
    CHECK(tip(slots.get_ref("fork").value().body) == winner.attempted);
    CHECK(tip(slots.get_ref("main").value().body) == original);
    std::printf("fork contenders: suppressed 200 op=%s, 412 op=%s\n", winner.operation, loser.operation);
}

void
recover(const live_write_config_t &run, const char *journal)
{
    CHECK(!run.allow_write);
    os_store_t store;
    store.backend = s3_slot_store_t::open(run);
    CHECK(store.backend && !store.backend->capabilities().writable_refs);
    bind(store, run, journal);
    auto      &log  = *store.journal;
    const auto scan = log.scan();
    CHECK(scan.complete() && scan.intents.size() == 5);
    const auto original = access_file(store, "main", false, false);
    const auto edited   = access_file(store, "fork", false, true);
    CHECK(original != edited && !store.users);
    size_t won = 0, lost = 0;
    for (const auto &record : scan.intents) {
        const auto &req   = record.request;
        const auto  proof = reconcile(*store.backend, log.binding(), log, record.op, 2);
        CHECK(!proof.attempted && !proof.retryable && !proof.backend_violation);
        if (record.kind == publication_kind_t::advance && req.branch() == "fork") {
            CHECK(req.prior() && format_hex64(req.prior()->head.tip_commit_id) == original);
            CHECK(req.prior()->version_token == slot_namespace(run) + "/lineage/slots/fork/1");
            if (format_hex64(req.head().tip_commit_id) == edited) {
                CHECK(proof.outcome == recovery_outcome_t::ok);
                ++won;
            }
            else {
                CHECK(proof.outcome == recovery_outcome_t::lost);
                ++lost;
            }
        }
        else
            CHECK(proof.outcome == recovery_outcome_t::ok);
    }
    CHECK(won == 1 && lost == 1);
    for (const auto &record : scan.intents) {
        const auto result = retire(*store.backend, log.binding(), log, record.op, 2);
        CHECK(result.cleanup == cleanup_t::retired);
    }
    const auto after = log.scan();
    CHECK(after.complete() && after.intents.empty());
    std::puts("fresh process: proved both outcomes and retired journal without a remote write");
}

void
exercise(live_write_config_t run)
{
    CHECK(run.allow_write && m7_s3::valid_run(run));
    std::string journal = std::string(OBJSTORE_TEST_DIR) + "/m78d-journal-XXXXXX";
    CHECK(::mkdtemp(journal.data()));
    std::printf("M7.8d bucket=%s region=%s prefix=%s (retained) journal=%s\n", run.bucket.c_str(),
                run.region.c_str(), run.prefix.c_str(), journal.c_str());
    write_fixture(run, journal.c_str()); // Release all writer state, including the journal lock.
    std::string exe = "/proc/self/exe", role = "--recover-slots", port = std::to_string(run.loopback_port);
    char       *args[] = {exe.data(),        role.data(), run.bucket.data(), run.region.data(),
                          run.prefix.data(), port.data(), journal.data(),    nullptr};
    pid_t       pid;
    CHECK(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(::rmdir(journal.c_str()) == 0); // Preserve the directory on any earlier failure.
}

#ifndef OBJSTORE_LIVE_S3_SLOTS
using server_t = s3_ref_emulator_t;

void
guards(server_t &server, live_write_config_t run)
{
    run.allow_write = false;
    CHECK(!m7_s3::connect_slots(run)); // GET only, no marker yet
    run.allow_write = true;
    auto bad        = run;
    bad.prefix += "/..";
    CHECK(!m7_s3::connect_slots(bad));
    auto client = m7_s3::connect_slots(run);
    CHECK(client && !m7_s3::connect_slots(run));
    for (auto key : {"_reserved", "lineage/refs/etag-probe", "lineage/slots/../1", "lineage/slots/b/0",
                     "lineage/slots/b/01", "lineage/slots/b/-1", "lineage/slots/b/1/2",
                     "lineage/slots/b/18446744073709551616"}) {
        CHECK(!client->ref_request("PUT", key, "*", {}, "x", 4096).ok);
        CHECK(!client->ref_request("GET", key, {}, {}, {}, 4096).ok);
    }
    const auto key = "lineage/slots/b/1";
    CHECK(!client->ref_request("DELETE", key, {}, {}, {}, 4096).ok);
    CHECK(!client->ref_request("PUT", key, {}, {}, "x", 4096).ok);
    CHECK(!client->ref_request("PUT", key, {}, "\"abc\"", "x", 4096).ok);
    run.allow_write = false;
    auto reader     = m7_s3::connect_slots(run);
    CHECK(reader && !reader->ref_request("PUT", key, "*", {}, "x", 4096).ok);
    server.stop();
    CHECK(server.log.size() == 4 && server.objects.size() == 1 && server.log[2].status == 412);
    server_t lost;
    lost.slots      = true;
    lost.run_prefix = server.run_prefix;
    lost.fault_next(server_t::fault_t::drop_reply_after_apply);
    lost.start();
    run.allow_write   = true;
    run.loopback_port = lost.port;
    CHECK(!s3_slot_store_t::open(run) && !s3_slot_store_t::open(run));
    lost.stop();
    CHECK(!lost.violations && !lost.signed_requests && lost.log.size() == 2 && lost.log[0].applied &&
          lost.log[0].status == 0 && lost.log[1].status == 412);
}

void
protocol(server_t &server, const live_write_config_t &run)
{
    auto s = s3_slot_store_t::open(run);
    CHECK(s);
    const auto absent = s->get_ref("b");
    CHECK(!absent && absent.error().code == errc_t::not_found);
    ref_head_t ref;
    ref.tip_commit_id.fill(1);
    ref.incarnation.fill(2);
    ref.generation.fill(3);
    const auto a       = encode_ref(ref).value();
    const auto initial = s->put_ref("b", a, if_none_match_star_t{});
    CHECK(initial.outcome == cas_outcome_t::ok);
    CHECK(s->put_ref("b", a, if_none_match_star_t{}).outcome == cas_outcome_t::lost);
    const if_match_t old{initial.version_token};
    CHECK(s->put_ref("other", a, old).outcome == cas_outcome_t::failed_pre_cas);
    auto foreign   = run;
    foreign.bucket = "other";
    const if_match_t elsewhere{slot_namespace(foreign) + "/lineage/slots/b/1"};
    CHECK(s->put_ref("b", a, elsewhere).outcome == cas_outcome_t::failed_pre_cas);
    CHECK(s->put_ref("b", a, if_match_t{old.expected_token + "0"}).outcome == cas_outcome_t::failed_pre_cas);
    CHECK(s->put_ref("b", {}, old).outcome == cas_outcome_t::failed_pre_cas);
    ref.generation.fill(4);
    const auto b = encode_ref(ref).value();
    ref.generation.fill(5);
    const auto   c = encode_ref(ref).value();
    std::barrier start(2);
    auto         compete = [&](const auto &target) {
        start.arrive_and_wait();
        return s->put_ref("b", target, old);
    };
    auto        left  = std::async(std::launch::async, [&] { return compete(b); });
    const auto  right = compete(c), first = left.get();
    const bool  won    = first.outcome == cas_outcome_t::ok;
    const auto &winner = won ? first : right;
    CHECK(winner.outcome == cas_outcome_t::ok && (won ? right : first).outcome == cas_outcome_t::lost);
    const auto current = s->get_ref("b").value();
    CHECK(current.version_token == winner.version_token && std::ranges::equal(current.body, won ? b : c));
    // Deliberate raw A-B-A: even byte-identical refs must get distinct slot tokens.
    const auto restored = s->put_ref("b", a, if_match_t{current.version_token});
    CHECK(restored.outcome == cas_outcome_t::ok && restored.version_token != old.expected_token &&
          restored.version_token != winner.version_token);
    CHECK(s->put_ref("b", b, old).outcome == cas_outcome_t::lost);
    s->drop_next_ack = true;
    for (auto fault : {server_t::fault_t::status_409, server_t::fault_t::status_503,
                       server_t::fault_t::drop_before_apply, server_t::fault_t::truncated_412}) {
        server.fault_next(fault);
        const auto token =
            fault == server_t::fault_t::truncated_412 ? old : if_match_t{restored.version_token};
        CHECK(s->put_ref("b", c, token).outcome == cas_outcome_t::unknown && s->drop_next_ack);
    }
    auto missing = [&](server_t::missing_t mode) {
        std::lock_guard lock(server.mu);
        server.missing = mode;
    };
    using missing_t = server_t::missing_t;
    for (auto mode : {missing_t::truncated, missing_t::other, missing_t::denied}) {
        missing(mode);
        const auto failed = s->get_ref("b");
        CHECK(!failed && failed.error().code == errc_t::io_error);
        CHECK(s->put_ref("b", c, if_match_t{restored.version_token}).outcome ==
              cas_outcome_t::failed_pre_cas);
    }
    missing(missing_t::normal);
    const auto head = s->get_ref("b").value();
    CHECK(head.version_token == restored.version_token && std::ranges::equal(head.body, a));
    const auto root = server.run_prefix + "lineage/slots/b/";
    {
        std::lock_guard lock(server.mu);
        CHECK(server.objects.at(root + "1").token == server.objects.at(root + "3").token);
        server.objects.at(root + "2").body.front() ^= 1;
    }
    CHECK(!s->get_ref("b"));
    CHECK(s->put_ref("b", c, old).outcome == cas_outcome_t::failed_pre_cas);
    {
        std::lock_guard lock(server.mu);
        server.objects.erase(root + "2"); // Damage the emulator, never issue a DELETE.
    }
    CHECK(!s->get_ref("b"));
    CHECK(s->put_ref("b", c, if_match_t{restored.version_token}).outcome == cas_outcome_t::failed_pre_cas);
    CHECK(s->put_ref("b", c, old).outcome == cas_outcome_t::failed_pre_cas);
    server.stop();
    CHECK(!server.objects.contains(root + "2") && !server.objects.contains(root + "4"));
    size_t contested = 0;
    for (const auto &r : server.log)
        if (r.key == root + "2" && r.method == "PUT")
            ++contested;
    CHECK(contested == 4); // race, stale replay and truncated 412
}

void
publication(server_t &server, const live_write_config_t &run)
{
    exercise(run);
    server.stop();
    const auto               root = server.run_prefix + "lineage/slots/";
    std::vector<std::string> slots;
    size_t                   ranges = 0, uploads = 0;
    bool                     recovery = false;
    for (const auto &r : server.log) {
        if (r.method == "GET" && r.key == server.run_prefix + "_reserved")
            recovery = true;
        if (recovery && r.key.contains("/packs/") && r.status == 206)
            ++ranges;
        if (r.method != "PUT")
            continue;
        CHECK(!recovery);
        if (r.key.starts_with(root)) {
            slots.push_back(r.key.substr(root.size()));
            CHECK(r.body.size() == k_ref_encoded_size);
            CHECK(slots.size() == 5 ? (!r.applied && r.status == 412) : (r.applied && r.status == 200));
        }
        else if (r.key.contains("/lineage/")) {
            CHECK(slots.size() != 2); // Fork creation uploaded no immutable object.
            ++uploads;
        }
    }
    CHECK((slots == std::vector<std::string>{"main/1", "main/2", "fork/1", "fork/2", "fork/2"}));
    CHECK(uploads && ranges && server.previous.empty());
}

void
offline(std::string_view which)
{
    if (which == "readback") {
        slot_readback::exercise(new_prefix);
        return;
    }
    server_t            server;
    live_write_config_t run{"bucket", "us-east-1", new_prefix(), true, server.port};
    server.run_prefix = run.prefix + "/";
    server.slots = server.mixed = true;
    server.tokens               = server_t::tokens_t::content;
    if (which.starts_with("restart_") || which.starts_with("race") || which == "protected" ||
        which == "budget" || which == "bounded" || which == "discovery" || which == "native")
        server.slot_contract =
            "M8.3/create-only/retained/no-lifecycle/loopback:" + std::to_string(server.port) +
            "/us-east-1/bucket/" + run.prefix;
    server.start();
    if (which == "protected") {
        slot_protected::exercise(server, run);
        return; // This case checks intentional violations separately.
    }
    if (which == "m87") {
        m87(run);
        server.stop();
    }
    else if (which == "guards")
        guards(server, run);
    else if (which == "budget")
        slot_budget::exercise(server, run);
    else if (which == "bounded")
        slot_bounded::exercise(server, run, new_prefix);
    else if (which == "discovery")
        slot_discovery::exercise(server, run);
    else if (which == "native")
        slot_native::exercise(server, run);
    else if (which.starts_with("restart_"))
        slot_restart::exercise(server, run, which);
    else if (which.starts_with("race"))
        slot_restart::race(server, run, which);
    else if (which == "protocol")
        protocol(server, run);
    else {
        CHECK(which == "publication");
        publication(server, run);
    }
    CHECK(!server.violations && !server.signed_requests);
    for (const auto &r : server.log) {
        CHECK(r.key.starts_with(server.run_prefix) && r.if_match.empty());
        if (r.method == "PUT")
            CHECK(r.if_none_match == "*");
    }
}
#endif
} // namespace

int
main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    int       status = 0; // A race child reports its publication outcome here.
    const int rc     = objstore_test::run_test_main([&] {
        if (argc == 7 && std::string_view(argv[1]) == "--recover-slots") {
            auto port = std::stoul(argv[5]);
#ifdef OBJSTORE_LIVE_S3_SLOTS
            CHECK(std::string_view(argv[5]) == "0");
#else
            CHECK(port > 0 && port <= 65535);
#endif
            recover({argv[2], argv[3], argv[4], false, unsigned(port)}, argv[6]);
            return;
        }
#ifdef OBJSTORE_LIVE_S3_SLOTS
        if (argc == 4 && std::string_view(argv[1]) == "--allow-live-s3-m87") {
            CHECK(std::string_view(argv[2]) == "gheber-hdf5-objstore-test" &&
                  std::string_view(argv[3]) == "us-east-2");
            m87({argv[2], argv[3], new_prefix(), true});
            return;
        }
        if (argc != 4 || std::string_view(argv[1]) != "--allow-live-s3-slots") {
            std::fprintf(stderr, "usage: %s --allow-live-s3-slots BUCKET REGION\n", argv[0]);
            throw failure_t("slot writes require separate opt-in");
        }
        exercise({argv[2], argv[3], new_prefix(), true});
#else
        const std::string_view role = argc > 1 ? argv[1] : "";
        if ((argc == 7 && role == "--restart") || (argc == 9 && role == "--race") ||
            (argc == 8 && role == "--race-read")) {
            const auto port = std::stoul(argv[3]);
            CHECK(port > 0 && port <= 65535);
            const live_write_config_t run{"bucket", "us-east-1", argv[2], true, unsigned(port)};
            if (role == "--race")
                status =
                    slot_restart::race_writer(run, argv[4], argv[5], argv[6], std::stoi(argv[7]), argv[8]);
            else if (role == "--race-read")
                slot_restart::race_reader(run, argv[4], argv[5], argv[6], std::stoi(argv[7]));
            else
                slot_restart::child(run, argv[4], argv[5], argv[6]);
            return;
        }
        CHECK(argc == 2);
        offline(argv[1]);
#endif
    });
    return rc ? rc : status;
}
