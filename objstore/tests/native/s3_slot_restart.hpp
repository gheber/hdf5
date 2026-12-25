#pragma once

// Only the parent owns the emulator. Each child starts with configuration and a journal path.
namespace slot_restart {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;
using access_t = m7_s3::slot_access_t;
using run_t    = m7_s3::live_write_config_t;
using outcome  = recovery_outcome_t;

inline void
child(const run_t &run, const std::string &identity, const char *path, std::string_view role)
{
    os_store_t store;
    store.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
    CHECK(store.backend && store.backend->capabilities().writable_refs);
    CHECK(os_store_bind_journal(&store, path, slot_namespace(run).c_str(), identity.c_str()) == OS_OK);
    auto       &backend = *store.backend;
    auto       &journal = *store.journal;
    const auto &binding = journal.binding();
    if (role == "writer" || role == "other") {
        auto *txn = closed_file(store, "main", true, true, role == "writer" ? -42 : -99);
        if (role == "writer") {
            CHECK(os_decide(txn, 1) == OS_OK && os_publish(txn) == OS_UNKNOWN);
            ::raise(SIGKILL); // No detach, lock release, or C++ cleanup.
        }
        publish(txn);
    }
    const auto scan = journal.scan();
    CHECK(scan.complete() && scan.intents.size() == 1);
    const auto &intent = scan.intents.front();
    const auto &req    = intent.request;
    const auto &op     = intent.op;
    CHECK(req.branch() == "main" && req.prior() && intent.staged.size() > 1);
    if (role != "other")
        CHECK(req.prior()->version_token == slot_namespace(run) + "/lineage/slots/main/2");
    auto proof = reconcile(backend, binding, journal, op, 8);
    if (role == "unknown") {
        CHECK(proof.outcome == outcome::unknown && !proof.retryable);
        CHECK(!retry_exact(backend, binding, journal, op).attempted);
        CHECK(retire(backend, binding, journal, op, 8).cleanup == cleanup_t::refused);
        CHECK(journal.load(op));
        return;
    }
    if (role == "retry" || role == "delayed") {
        CHECK(proof.outcome == outcome::unknown && proof.retryable);
        CHECK(retire(backend, binding, journal, op, 8).cleanup == cleanup_t::refused);
        CHECK(!retry_exact(backend, binding, journal, op, sha256_t{}).attempted);
        const auto retry = retry_exact(backend, binding, journal, op);
        CHECK(retry.attempted && retry.outcome == (role == "retry" ? outcome::ok : outcome::unknown));
        proof = reconcile(backend, binding, journal, op, 8);
        CHECK(proof.outcome == outcome::ok && !proof.retryable);
        ::raise(SIGKILL); // Interrupt recovery before retirement.
    }
    const auto expected = role == "conflict" ? outcome::lost : outcome::ok;
    CHECK(proof.outcome == expected && !proof.retryable && !proof.backend_violation);
    CHECK(!retry_exact(backend, binding, journal, op).attempted);
    const auto result = retire(backend, binding, journal, op, 8);
    CHECK(result.proof.outcome == expected && result.cleanup == cleanup_t::retired);
    CHECK(!retry_exact(backend, binding, journal, op).attempted);
    CHECK(journal.scan().intents.empty());
}

inline std::string
journal_dir()
{
    std::string path = std::string(OBJSTORE_TEST_DIR) + "/m81-journal-XXXXXX";
    CHECK(::mkdtemp(path.data()));
    return path;
}

inline std::string
provision(const run_t &run, const std::string &identity, const char *setup)
{
    os_store_t store;
    store.backend = s3_slot_store_t::loopback(run, access_t::provision, identity);
    CHECK(store.backend &&
          !s3_slot_store_t::loopback(run, access_t::attach, format_hex32(mint_id128().value())));
    CHECK(os_store_bind_journal(&store, setup, slot_namespace(run).c_str(), identity.c_str()) == OS_OK);
    genesis_spec_t spec;
    spec.branch = "main";
    auto &log   = *store.journal;
    CHECK(create_genesis(*store.backend, log, spec).status == publish_status_t::published);
    const auto base = access_file(store, "main", true, false);
    const auto scan = log.scan();
    CHECK(scan.complete() && scan.intents.size() == 2);
    for (const auto &intent : scan.intents)
        CHECK(retire(*store.backend, log.binding(), log, intent.op, 8).cleanup == cleanup_t::retired);
    return base;
}

enum race_exit_t : int { race_won = 10, race_lost = 20, race_unknown = 30 };

inline int
race_writer(const run_t &run, const std::string &identity, const char *path, std::string_view base,
            int replacement, std::string_view which)
{
    os_store_t store;
    store.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
    CHECK(store.backend && store.backend->capabilities().writable_refs);
    CHECK(os_store_bind_journal(&store, path, slot_namespace(run).c_str(), identity.c_str()) == OS_OK);
    CHECK(!local_journal_t::open(path, store.journal->binding()));
    auto *txn = closed_file(store, "main", true, true, replacement);
    CHECK(std::string_view(txn->info.pin) == base && os_decide(txn, 1) == OS_OK);
    const auto rc = os_publish(txn);
    os_info_t  info{};
    CHECK(os_info(txn, &info) == OS_OK && std::string_view(info.pin) == base);
    CHECK(std::string_view(info.attempted).size() == 64 && std::string_view(info.attempted) != base);
    CHECK(std::string_view(info.operation).size() == 32);
    int code = 0;
    if (rc == OS_OK) {
        CHECK(which == "race" && info.state == OS_PUBLISHED);
        CHECK(os_publish(txn) == OS_REFUSED && os_free(&txn) == OS_OK);
        code = race_won;
    }
    else if (rc == OS_LOST) {
        os_recovery_t recovery{};
        CHECK(info.state == OS_DEFEATED && os_publish(txn) == OS_REFUSED);
        CHECK(os_retry_exact(txn, &recovery) == OS_REFUSED && !recovery.attempted);
        CHECK(os_free(&txn) == OS_OK);
        code = race_lost;
    }
    else {
        CHECK(rc == OS_UNKNOWN && which == "race_lost_reply" && info.state == OS_UNRESOLVED);
        CHECK(os_free(&txn) == OS_BUSY && os_detach(txn) == OS_OK && os_free(&txn) == OS_OK);
        code = race_unknown;
    }
    CHECK(!store.users);
    const auto scan = store.journal->scan();
    CHECK(scan.complete() && scan.intents.size() == 1);
    return code;
}

inline void
race_reader(const run_t &run, const std::string &identity, const char *base, const char *winner, int visible)
{
    os_store_t slots;
    slots.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
    CHECK(slots.backend && !slots.journal);
    CHECK(access_file(slots, "main", false, true, 0, visible) == winner && !slots.users);

    const auto     cfg = run_reader(run);
    os_s3_config_t s3_cfg{cfg.bucket.c_str(),
                          cfg.region.c_str(),
                          cfg.lineage_prefix.c_str(),
                          cfg.external_prefix.c_str(),
                          nullptr,
                          0,
                          cfg.loopback_port};
    os_store_t    *readonly = nullptr;
    CHECK(os_store_open_s3(&s3_cfg, nullptr, nullptr, &readonly) == OS_OK && readonly);
    CHECK(access_file(*readonly, winner, false, true, 0, visible) == winner);
    CHECK(access_file(*readonly, base, false, false) == base);
    CHECK(os_store_free(&readonly) == OS_OK);
}

inline void
race(server_t &server, run_t run, std::string_view which)
{
    CHECK(which == "race" || which == "race_lost_reply");
    const bool  lost_reply = which == "race_lost_reply";
    std::string identity   = format_hex32(mint_id128().value());
    auto        setup      = journal_dir();
    auto        left_dir   = journal_dir();
    auto        right_dir  = journal_dir();
    CHECK(left_dir != right_dir && left_dir != setup && right_dir != setup);
    auto base = provision(run, identity, setup.c_str());

    const auto slots_prefix = server.run_prefix + "lineage/slots/";
    const auto root         = slots_prefix + "main/";
    const auto key          = root + "3";
    server.arm_rendezvous(key, 2, std::chrono::seconds(15));
    if (lost_reply)
        server.fault_next(server_t::fault_t::drop_reply_after_apply, key);

    std::string exe = "/proc/self/exe", port = std::to_string(run.loopback_port);
    auto        start_writer = [&](std::string &dir, std::string value) {
        std::string flag = "--race", mode(which);
        char       *args[] = {exe.data(), flag.data(), run.prefix.data(), port.data(), identity.data(),
                              dir.data(), base.data(), value.data(),      mode.data(), nullptr};
        pid_t       pid{};
        CHECK(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
        return pid;
    };
    const pid_t left_pid  = start_writer(left_dir, "-42");
    const pid_t right_pid = start_writer(right_dir, "-99");
    int         left_raw = 0, right_raw = 0;
    CHECK(waitpid(left_pid, &left_raw, 0) == left_pid);
    CHECK(waitpid(right_pid, &right_raw, 0) == right_pid);
    CHECK(WIFEXITED(left_raw) && WIFEXITED(right_raw));
    const int left_rc = WEXITSTATUS(left_raw), right_rc = WEXITSTATUS(right_raw);
    {
        std::lock_guard g(server.gate.mu);
        CHECK(server.gate.arrived == 2 && server.gate.present == 0 && server.gate.open &&
              !server.gate.timed_out);
    }
    const int expected_win = lost_reply ? race_unknown : race_won;
    CHECK((left_rc == expected_win && right_rc == race_lost) ||
          (left_rc == race_lost && right_rc == expected_win));
    const bool left_won = left_rc == expected_win;

    const auto  base_id = parse_hex64(base).value();
    std::string winner_commit, loser_commit, winner_body, loser_body;
    {
        const journal_binding_t binding{slot_namespace(run), parse_hex32(identity).value()};
        auto                    left_log  = local_journal_t::open(left_dir, binding).value();
        auto                    right_log = local_journal_t::open(right_dir, binding).value();
        const auto              left_scan = left_log->scan(), right_scan = right_log->scan();
        CHECK(left_scan.complete() && left_scan.intents.size() == 1);
        CHECK(right_scan.complete() && right_scan.intents.size() == 1);
        const auto &a = left_scan.intents.front(), &b = right_scan.intents.front();
        CHECK(a.op != b.op && a.kind == publication_kind_t::advance && b.kind == publication_kind_t::advance);
        CHECK(a.request.head().tip_commit_id != b.request.head().tip_commit_id);
        CHECK(a.request.head().incarnation == b.request.head().incarnation);
        CHECK(a.request.head().generation != b.request.head().generation);
        CHECK(!std::ranges::equal(a.request.body(), b.request.body()));
        for (const auto *intent : {&a, &b}) {
            const auto &req = intent->request;
            CHECK(req.branch() == "main" && req.prior() && intent->staged.size() > 1);
            CHECK(req.prior()->head.tip_commit_id == base_id);
            CHECK(req.prior()->version_token == slot_namespace(run) + "/lineage/slots/main/2");
            const auto  commit_hex = format_hex64(req.head().tip_commit_id);
            const auto  commit_key = server.run_prefix + "lineage/commits/" + commit_hex;
            std::string raw;
            {
                std::lock_guard lock(server.mu);
                raw = server.objects.at(commit_key).body;
            }
            const auto decoded = decode_commit(std::as_bytes(std::span(raw))).value();
            CHECK(decoded.branch == "main" && decoded.op_id == intent->op && decoded.parent_id == base_id);
        }
        const auto &win_req  = (left_won ? a : b).request;
        const auto &lose_req = (left_won ? b : a).request;
        winner_commit        = format_hex64(win_req.head().tip_commit_id);
        loser_commit         = format_hex64(lose_req.head().tip_commit_id);
        winner_body.assign(reinterpret_cast<const char *>(win_req.body().data()), win_req.body().size());
        loser_body.assign(reinterpret_cast<const char *>(lose_req.body().data()), lose_req.body().size());
    }

    size_t after_writers = 0;
    {
        std::lock_guard lock(server.mu);
        after_writers = server.log.size();
    }
    auto run_restart = [&](std::string role, std::string &dir) {
        std::string flag   = "--restart";
        char       *args[] = {exe.data(),      flag.data(), run.prefix.data(), port.data(),
                              identity.data(), dir.data(),  role.data(),       nullptr};
        pid_t       pid{};
        CHECK(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    auto &winner_dir = left_won ? left_dir : right_dir;
    auto &loser_dir  = left_won ? right_dir : left_dir;
    run_restart("conflict", loser_dir);
    run_restart("success", winner_dir);

    {
        std::string flag = "--race-read", visible = std::to_string(left_won ? -42 : -99);
        char       *args[] = {exe.data(),          flag.data(),          run.prefix.data(),
                              port.data(),         identity.data(),      base.data(),
                              winner_commit.data(), visible.data(),      nullptr};
        pid_t       pid{};
        CHECK(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    server.stop();
    CHECK(::rmdir(setup.c_str()) == 0 && ::rmdir(left_dir.c_str()) == 0 && ::rmdir(right_dir.c_str()) == 0);

    std::vector<server_t::observed_t> contested;
    std::vector<std::string>          slot_puts;
    size_t                            markers = 0;
    for (size_t i = 0; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        if (r.method != "PUT")
            continue;
        CHECK(i < after_writers);
        if (r.key.ends_with("/_reserved"))
            ++markers;
        if (r.key.starts_with(slots_prefix)) {
            slot_puts.push_back(r.key.substr(slots_prefix.size()));
            if (r.key == key)
                contested.push_back(r);
        }
    }
    CHECK(markers == 1 && (slot_puts == std::vector<std::string>{"main/1", "main/2", "main/3", "main/3"}));
    CHECK(contested.size() == 2 && contested[0].body != contested[1].body);
    CHECK(contested[0].applied && contested[0].status == (lost_reply ? 0 : 200) &&
          contested[0].body == winner_body);
    CHECK(!contested[1].applied && contested[1].status == 412 && contested[1].body == loser_body);
    CHECK(server.objects.at(key).body == winner_body && server.previous.empty());
    CHECK(!server.objects.contains(root + "4") && winner_commit != loser_commit);
}

inline void
exercise(server_t &server, run_t run, std::string_view which)
{
    std::string identity = format_hex32(mint_id128().value());
    auto        journal  = journal_dir();
    auto        setup    = journal_dir();
    auto        spawn    = [&](std::string role, std::string path, bool killed = false) {
        std::string exe = "/proc/self/exe", flag = "--restart", port = std::to_string(run.loopback_port);
        char       *args[] = {exe.data(),      flag.data(), run.prefix.data(), port.data(),
                              identity.data(), path.data(), role.data(),       nullptr};
        pid_t       pid;
        CHECK(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
        int status;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(killed ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL
                               : WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    auto bad          = run;
    bad.loopback_port = 0;
    CHECK(!s3_slot_store_t::loopback(bad, access_t::attach, identity));
    bad             = run;
    bad.allow_write = false;
    CHECK(!s3_slot_store_t::loopback(bad, access_t::attach, identity));
    CHECK(!s3_slot_store_t::loopback(run, access_t::attach, identity));
    provision(run, identity, setup.c_str());
    const auto root = server.run_prefix + "lineage/slots/main/";
    const auto key  = root + "3";
    const bool lost = which == "restart_lost", delayed = which == "restart_delayed";
    const bool compete = which == "restart_compete";
    using fault        = server_t::fault_t;
    server.fault_next(lost      ? fault::drop_reply_after_apply
                      : delayed ? fault::delay_until_retry
                                : fault::drop_before_apply,
                      key);
    spawn("writer", journal, true);
    if (lost || compete)
        spawn("other", setup);
    size_t recovery;
    {
        std::lock_guard lock(server.mu);
        recovery = server.log.size();
    }
    if (which == "restart_evidence") {
        for (auto mode : {server_t::missing_t::denied, server_t::missing_t::truncated,
                          server_t::missing_t::malformed, server_t::missing_t::other}) {
            {
                std::lock_guard lock(server.mu);
                server.missing = mode;
            }
            spawn("unknown", journal);
        }
        std::string pack, original;
        {
            std::lock_guard lock(server.mu);
            server.missing = server_t::missing_t::normal;
            for (const auto &r : server.log)
                if (r.method == "PUT" && r.key.contains("/packs/"))
                    pack = r.key;
            CHECK(!pack.empty());
            server.objects.at(pack).body.back() ^= 1;
        }
        spawn("unknown", journal);
        {
            std::lock_guard lock(server.mu);
            server.objects.at(pack).body.back() ^= 1;
            // Break only the parent link: keep slot 2 (the journal predecessor) intact.
            auto       &first  = server.objects.at(root + "1").body;
            const auto &second = server.objects.at(root + "2").body;
            auto        head   = decode_ref(std::as_bytes(std::span(first))).value();
            const auto  prior  = decode_ref(std::as_bytes(std::span(second))).value();
            CHECK(head.tip_commit_id != prior.tip_commit_id);
            head.tip_commit_id = prior.tip_commit_id;
            const auto bytes   = encode_ref(head).value();
            original           = first;
            first.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }
        spawn("unknown", journal);
        {
            std::lock_guard lock(server.mu);
            server.objects.at(root + "1").body = std::move(original);
            for (size_t i = recovery; i < server.log.size(); ++i)
                CHECK(server.log[i].method != "PUT");
        }
        auto foreign   = run;
        foreign.region = "us-west-2";
        CHECK(!s3_slot_store_t::loopback(foreign, access_t::attach, identity));
        auto              backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
        journal_binding_t binding{slot_namespace(run), parse_hex32(identity).value()};
        auto              log = local_journal_t::open(journal, binding).value();
        const auto        scan = log->scan();
        const auto       &intent = scan.intents.at(0);
        binding.store_namespace = slot_namespace(foreign);
        CHECK(backend && !backend->accepts_recovery(binding, intent));
        CHECK(!retry_exact(*backend, binding, *log, intent.op).attempted);
        CHECK(retire(*backend, binding, *log, intent.op, 8).cleanup == cleanup_t::refused);
    }
    if (!lost && !compete)
        spawn(delayed ? "delayed" : "retry", journal, true);
    spawn(compete ? "conflict" : "success", journal);
    server.stop();
    CHECK(::rmdir(setup.c_str()) == 0 && ::rmdir(journal.c_str()) == 0);
    std::vector<server_t::observed_t> puts;
    size_t                            markers = 0, retries = 0;
    for (size_t i = 0; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        if (r.method != "PUT")
            continue;
        if (i >= recovery) {
            CHECK(r.key == key);
            ++retries;
        }
        if (r.key.ends_with("/_reserved"))
            ++markers;
        if (r.key == key)
            puts.push_back(r);
    }
    // The delayed PUT enters the emulator log when it linearizes, just before the retry.
    CHECK(markers == 1 && retries == (delayed ? 2u : lost || compete ? 0u : 1u));
    CHECK(puts.size() == (lost ? 1u : 2u) && puts.front().status == 0);
    CHECK(puts.front().applied == (lost || delayed));
    if (!lost) {
        CHECK((puts.front().body == puts.back().body) == !compete);
        CHECK(puts.back().status == (delayed ? 412 : 200) && puts.back().applied == !delayed);
    }
    CHECK(server.objects.at(key).body == puts.back().body && server.previous.empty());
    CHECK(server.objects.contains(root + "4") == lost && !server.objects.contains(root + "5"));
}
} // namespace slot_restart
