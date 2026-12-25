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
    {
        os_store_t store;
        store.backend = s3_slot_store_t::loopback(run, access_t::provision, identity);
        CHECK(store.backend &&
              !s3_slot_store_t::loopback(run, access_t::attach, format_hex32(mint_id128().value())));
        CHECK(os_store_bind_journal(&store, setup.c_str(), slot_namespace(run).c_str(), identity.c_str()) ==
              OS_OK);
        genesis_spec_t spec;
        spec.branch = "main";
        auto &log   = *store.journal;
        CHECK(create_genesis(*store.backend, log, spec).status == publish_status_t::published);
        access_file(store, "main", true, false);
        const auto scan = log.scan();
        CHECK(scan.complete() && scan.intents.size() == 2);
        for (const auto &intent : scan.intents)
            CHECK(retire(*store.backend, log.binding(), log, intent.op, 8).cleanup == cleanup_t::retired);
    }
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
        auto foreign            = run;
        foreign.region          = "us-west-2";
        auto              wrong = s3_slot_store_t::loopback(foreign, access_t::attach, identity);
        journal_binding_t binding{slot_namespace(run), parse_hex32(identity).value()};
        auto              log = local_journal_t::open(journal, binding).value();
        const auto        op  = log->scan().intents.at(0).op;
        CHECK(wrong && !retry_exact(*wrong, binding, *log, op).attempted);
        CHECK(retire(*wrong, binding, *log, op, 8).cleanup == cleanup_t::refused);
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
