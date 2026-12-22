// M7.7b: only the parent emulator survives the writer. No local base or object directory.
#include <array>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "native.hpp"
#include "objstore/s3_store.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_ref_store.hpp"
#include "s3_upload.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
constexpr hsize_t count = 8192, first = 3000, changed = 73;
using values_t = std::array<int, count>;

result_t<put_receipt_t>
put(m7_s3::transport_t &client, immutable_kind_t kind, std::string_view id, std::span<const std::byte> data)
{
    if (sha256_hex(data).value() != id)
        return std::unexpected(objstore::error_t{errc_t::invalid_argument, "wrong object id"});
    if (auto receipt = upload(client, kind, data))
        return *receipt;
    return std::unexpected(objstore::error_t{errc_t::io_error, "upload verification failed"});
}

std::string
tip(std::span<const std::byte> body)
{
    return format_hex64(decode_ref(body).value().tip_commit_id);
}

std::string
publish(os_txn_t *txn)
{
    CHECK(os_decide(txn, 1) == OS_OK && os_publish(txn) == OS_OK);
    os_info_t info{};
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
    CHECK(os_free(&txn) == OS_OK);
    return info.attempted;
}

std::string
access_file(os_store_t &store, const char *branch, bool writing, bool forked)
{
    os_txn_t *txn = nullptr;
    CHECK(os_begin(&store, writing ? OS_UPDATE : OS_BRANCH, branch, nullptr, "native.h5", 1, &txn) == OS_OK);
    hid_t p = H5Pcreate(H5P_FILE_ACCESS), file = -1;
    CHECK(H5Pset_fapl_objstore(p, txn) >= 0);
    if (writing && !forked) {
        // Only the empty genesis needs creation. Keep os_open's zero-EOF refusal intact.
        CHECK(native_fapl(p, txn) && !txn->info.eof);
        txn->info.state = OS_OPENING;
        txn->creating = txn->armed = true;
        file                       = H5Fcreate("native.h5", H5F_ACC_TRUNC, H5P_DEFAULT, p);
        txn->creating              = false;
        CHECK(file >= 0 && !txn->armed && txn->info.attachments == 1 && !txn->info.veto);
        txn->primary    = file;
        txn->info.state = OS_ACTIVE;
    }
    else
        CHECK(os_open(txn, p, &file) == OS_OK);
    CHECK(H5Pclose(p) >= 0);
    values_t values{};
    hid_t    space = H5Screate_simple(1, &count, nullptr);
    CHECK(space >= 0);
    if (writing && !forked) {
        hid_t d = H5Dcreate2(file, "values", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        for (size_t i = 0; i < count; ++i)
            values[i] = int(i) + 1;
        CHECK(d >= 0 && H5Dwrite(d, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
        CHECK(H5Dclose(d) >= 0);
    }
    else {
        hid_t d = H5Dopen2(file, "values", H5P_DEFAULT);
        CHECK(d >= 0);
        if (writing) {
            hid_t mem = H5Screate_simple(1, &changed, nullptr);
            CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, &first, nullptr, &changed, nullptr) >= 0);
            values.fill(-42);
            CHECK(H5Dwrite(d, H5T_NATIVE_INT, mem, space, H5P_DEFAULT, values.data()) >= 0);
            CHECK(H5Sclose(mem) >= 0);
        }
        else {
            CHECK(H5Dread(d, H5T_NATIVE_INT, space, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
            for (size_t i = 0; i < count; ++i)
                CHECK(values[i] == (forked && i >= first && i < first + changed ? -42 : int(i) + 1));
            std::printf("%s pin=%s verified %zu values\n", branch, txn->info.pin, values.size());
        }
        CHECK(H5Dclose(d) >= 0);
    }
    CHECK(H5Sclose(space) >= 0 && os_close(txn) == OS_OK);
    if (writing)
        return publish(txn);
    std::string pin = txn->info.pin;
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
    return pin;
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
