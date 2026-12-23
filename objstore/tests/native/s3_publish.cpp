// M7.7b: only the parent emulator survives the writer. No local base or object directory.
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "s3_publish_fixture.hpp"
#include "objstore/s3_store.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_ref_store.hpp"
#include "s3_upload.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
result_t<put_receipt_t>
put(m7_s3::transport_t &client, immutable_kind_t kind, std::string_view id, std::span<const std::byte> data)
{
    if (sha256_hex(data).value() != id)
        return std::unexpected(objstore::error_t{errc_t::invalid_argument, "wrong object id"});
    if (auto receipt = upload(client, kind, data))
        return *receipt;
    return std::unexpected(objstore::error_t{errc_t::io_error, "upload verification failed"});
}

void
child(unsigned port, bool writer)
{
    s3_store_config_t cfg;
    cfg.bucket        = "bucket";
    cfg.region        = "us-west-2";
    cfg.loopback_port = port;
    os_store_t store;
    store.source = s3_store_t::open(cfg).value();
    auto backend = std::make_unique<s3_ref_store_t>(port, *store.source, true, writer ? put : nullptr);
    CHECK(backend->usable());
    store.backend = std::move(backend);
    auto head     = [&](const char *name) { return tip(store.backend->get_ref(name).value().body); };
    if (writer) {
        scratch_dir_t dir("native_s3_publish", false);
        auto          journal = dir.lineage_root().parent_path() / "journal";
        CHECK(::mkdir(journal.c_str(), 0700) == 0);
        CHECK(os_store_bind_journal(&store, journal.c_str(), "loopback",
                                    "00000000000000000000000000000001") == OS_OK);
        genesis_spec_t spec;
        spec.branch = "main";
        CHECK(create_genesis(*store.backend, *store.journal, spec).status == publish_status_t::published);
        auto original = access_file(store, "main", true, false);
        CHECK(head("main") == original);
        os_txn_t *fork = nullptr;
        CHECK(os_begin(&store, OS_FORK, original.c_str(), "fork", nullptr, 1, &fork) == OS_OK);
        publish(fork);
        CHECK(head("fork") == original);
        auto edited = access_file(store, "fork", true, true);
        CHECK(edited != original && head("main") == original && head("fork") == edited);
        store.journal.reset();
    }
    else {
        auto original = access_file(store, "main", false, false);
        auto edited   = access_file(store, "fork", false, true);
        CHECK(original != edited && head("main") == original && head("fork") == edited);
    }
    CHECK(!store.users);
}

void
exercise(char *exe)
{
    s3_ref_emulator_t server;
    server.mixed = true;
    server.start();
    auto run = [&](std::string role) {
        auto  port   = std::to_string(server.port);
        char *args[] = {exe, role.data(), port.data(), nullptr};
        pid_t pid;
        CHECK(posix_spawn(&pid, exe, nullptr, nullptr, args, environ) == 0);
        int status;
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    run("writer");
    size_t boundary;
    {
        std::lock_guard lock(server.mu);
        boundary = server.log.size();
    }
    run("reader");
    server.stop();
    CHECK(!server.violations && !server.signed_requests);
    std::vector<size_t>   refs;
    std::set<std::string> fetched;
    size_t                ranges = 0, uploads = 0, immutable_bytes = 0, ref_bytes = 0;
    for (size_t i = 0; i < server.log.size(); ++i) {
        const auto &r = server.log[i];
        if (r.method == "PUT") {
            CHECK(i < boundary);
            if (r.key.starts_with("lineage/refs/")) {
                CHECK(r.applied && r.status == 200);
                refs.push_back(i);
                ref_bytes += r.body.size();
            }
            else {
                CHECK(refs.size() != 2); // No immutable PUT between main publication and fork creation.
                CHECK(r.if_none_match == "*" && r.if_match.empty() && (r.status == 200 || r.status == 412));
                const auto &verify = server.log.at(i + 1);
                CHECK(verify.method == "GET" && verify.key == r.key && verify.status == 200);
                ++uploads;
                immutable_bytes += r.body.size();
            }
        }
        if (i >= boundary && r.method == "GET") {
            CHECK(r.status == 200 || r.status == 206);
            fetched.insert(r.key);
            if (r.key.starts_with("lineage/packs/") && r.status == 206)
                ++ranges;
        }
    }
    CHECK(refs.size() == 4 && uploads && ranges);
    for (size_t n = 0; n < 4; n += 2) {
        const auto &create = server.log[refs[n]], &update = server.log[refs[n + 1]];
        std::string key = n ? "lineage/refs/fork" : "lineage/refs/main";
        CHECK(create.key == key && update.key == key && create.if_none_match == "*");
        CHECK(update.if_match == server.previous.at(key).token && server.objects.at(key).body == update.body);
        auto id = tip(std::as_bytes(std::span(update.body)));
        CHECK(fetched.contains(key) && fetched.contains("lineage/commits/" + id));
        if (!n)
            CHECK(id == tip(std::as_bytes(std::span(server.log[refs[2]].body))));
    }
    CHECK(std::ranges::any_of(fetched, [](const auto &k) { return k.starts_with("lineage/nodes/"); }));
    std::printf("writer requests=%zu verified immutable PUTs=%zu fork immutable PUTs=0 ref PUTs=%zu "
                "reader requests=%zu pack ranges=%zu\n",
                boundary, uploads, refs.size(), server.log.size() - boundary, ranges);
    std::printf("PUT body bytes: immutable=%zu refs=%zu total=%zu\n", immutable_bytes, ref_bytes,
                immutable_bytes + ref_bytes);
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        if (argc == 1)
            exercise(argv[0]);
        else {
            CHECK(argc == 3);
            child(std::stoul(argv[2]), std::string_view(argv[1]) == "writer");
        }
    });
}
