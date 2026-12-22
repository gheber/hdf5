#include "test_map.h"
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <sys/wait.h>
#include <unistd.h>

#include "test_binding.hpp"
#include "gates.hpp"
#include "native.hpp" // Read the actual ref through the single open store, outside the observer.

namespace fs = std::filesystem;
namespace gates {
traffic_t
traffic()
{
    CHECK(!trace().lost);
    traffic_t totals;
    for (const auto &r : trace().requests) {
        if (r.op == "put_ref") {
            CHECK(r.condition);
            ++totals.refs;
        }
        if (r.op == "put_immutable") {
            CHECK(r.kind && r.length == r.bytes.size() && r.length);
            auto &put = totals.puts.at(static_cast<size_t>(*r.kind));
            ++put.count;
            put.bytes += r.length;
        }
    }
    return totals;
}

size_t
count(string_view op)
{
    return std::ranges::count(trace().events, op, &nt::event_t::op);
}

const nt::event_t &
last(string_view op)
{
    for (const auto &e : std::views::reverse(trace().events))
        if (e.op == op)
            return e;
    CHECK(false);
}

os_info_t
info(os_txn_t *t)
{
    os_info_t i;
    CHECK(os_info(t, &i) == OS_OK);
    return i;
}

static hid_t
latest()
{
    auto p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_libver_bounds(p, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    return p;
}

hid_t
fapl(os_txn_t *t)
{
    auto p = latest();
    CHECK(H5Pset_fapl_objstore(p, t) >= 0);
    H5F_close_degree_t degree;
    CHECK(H5Pget_fclose_degree(p, &degree) >= 0 && degree == H5F_CLOSE_SEMI);
    return p;
}

hid_t
open_file(os_txn_t *t)
{
    auto  p = fapl(t);
    hid_t f;
    CHECK(os_open(t, p, &f) == OS_OK && f >= 0 && H5Pclose(p) >= 0);
    auto i = info(t);
    CHECK(i.state == OS_ACTIVE && i.attachments == 1 && i.owns_file && !i.veto);
    CHECK(last("H5Fget_intent").result >= 0 && last("H5Fget_intent").flags == last("open").flags);
    return f;
}

void
barred(os_txn_t *t)
{
    auto state    = info(t).state;
    auto requests = trace().requests.size();
    CHECK(os_decide(t, 1) == OS_INVALID && os_publish(t) == OS_REFUSED);
    CHECK(info(t).state == state && trace().requests.size() == requests);
}

void
cleanup(os_txn_t *&t)
{
    auto before = info(t);
    CHECK(os_free(&t) == OS_BUSY && t);
    CHECK(os_release(t) == OS_OK && os_release(t) == OS_OK);
    auto i = info(t);
    CHECK(i.state == OS_RELEASED && i.veto && !i.attachments && !i.owns_file && !i.borrows);
    barred(t);
    CHECK(os_abort(t) == OS_OK && os_abort(t) == OS_OK && os_release(t) == OS_OK);
    i = info(t);
    CHECK(i.state == OS_ABORTED && string_view(i.pin) == before.pin);
    CHECK(i.first_failure == before.first_failure && string_view(i.callback) == before.callback);
    CHECK(string_view(i.code) == before.code && string_view(i.reason) == before.reason);
    CHECK(os_free(&t) == OS_OK && !t && os_free(&t) == OS_OK);
}

fixture_t::fixture_t(string_view test)
{
    auto root = fs::absolute("store"), external = fs::absolute("external");
    CHECK(fs::create_directory(external));
    genesis_spec_t spec;
    spec.branch = "main";
    if (!test.starts_with("n6_zero")) {
        auto path = external / "base.h5";
        auto p    = latest();
        CHECK(H5Pset_fapl_sec2(p) >= 0);
        auto f = H5Fcreate(path.c_str(), H5F_ACC_EXCL, H5P_DEFAULT, p);
        CHECK(f >= 0 && H5Fclose(f) >= 0 && H5Pclose(p) >= 0);
        length = fs::file_size(path);
        CHECK(length > 64);
        if (test.starts_with("n5_short"))
            fs::resize_file(path, --length);
        std::ifstream in(path, std::ios::binary);
        nt::bytes_t   bytes(length);
        CHECK(in.read(reinterpret_cast<char *>(bytes.data()), length));
        CHECK(bytes[8] == std::byte{3});
        auto digest = sha256(bytes);
        CHECK(digest);
        spec.base = commit_base_binding_t{"base.h5", {}, length, *digest};
    }
    {
        auto backend = local_store_t::open({root, external, true});
        auto journal = objstore_test::native_journal(".");
        CHECK(backend && create_genesis(**backend, *journal, spec).status == publish_status_t::published);
    }
    CHECK(os_store_open(root.c_str(), external.c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, ".") == OS_OK);
    original        = current();
    pin             = format_hex64(original.head.tip_commit_id);
    trace().enabled = true;
    trace().phase   = test;
}

loaded_ref_t
fixture_t::current() const
{
    auto ref = read_ref(*store->backend, "main");
    CHECK(ref && !ref->version_token.empty());
    return *ref;
}

void
fixture_t::unchanged() const
{
    auto now = current();
    CHECK(now.head == original.head && now.version_token == original.version_token);
    CHECK(traffic().refs == 0);
}

os_txn_t *
fixture_t::begin(os_mode_t mode) const
{
    os_txn_t *t        = nullptr;
    auto      selector = mode == OS_FORK || mode == OS_COMMIT ? pin.c_str() : "main";
    CHECK(test_begin(store, mode, selector, mode == OS_FORK ? "new" : nullptr,
                     mode == OS_FORK ? nullptr : "logical.h5", 1, &t) == OS_OK);
    auto i = info(t);
    CHECK(i.serial && i.state == OS_READY && i.pin == pin && !i.veto && !i.attachments && !i.borrows);
    CHECK(!i.eoa && i.eof == (mode == OS_FORK ? 0 : length));
    auto held = store;
    CHECK(os_store_free(&held) == OS_BUSY && held == store);
    return t;
}
} // namespace gates

int
main(int argc, char **argv)
{
    using namespace gates;
    CHECK(argc == 2 || argc == 3);
    string_view test = argv[1];
    if (test == "discard")
        return 0;
    if (argc == 2) {
        // Only this coordinator owns the directory. No HDF5 or store state across fork.
        char dir[] = "native-gates-XXXXXX";
        CHECK(mkdtemp(dir));
        auto self = fs::absolute(argv[0]);
        auto pid  = fork();
        CHECK(pid >= 0);
        if (!pid) {
            execl(self.c_str(), self.c_str(), argv[1], dir, nullptr);
            _exit(127);
        }
        int   status;
        pid_t waited;
        do {
            waited = waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        CHECK(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        if (test.starts_with("n7_ref_") || test.starts_with("n7_fork_")) {
            auto scan = objstore_test::native_journal(dir)->scan();
            CHECK(scan.complete() && scan.intents.size() == 2); // Genesis and detached operation.
            const bool forked = test.starts_with("n7_fork_");
            const auto kind   = forked ? publication_kind_t::fork : publication_kind_t::advance;
            auto       intent = std::ranges::find(scan.intents, kind, &journal_intent_t::kind);
            CHECK(intent != scan.intents.end() && intent->staged.empty() == forked);
        }
        fs::remove_all(dir);
        return 0;
    }
    fs::current_path(argv[2]);
    CHECK(H5open() >= 0 && H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr) >= 0);
    fixture_t s(test);
    if (test.starts_with("n7_") || test.starts_with("n5_n7_"))
        publication(s, test, argv[0]);
    else
        lifetime(s, test);
    CHECK(trace().enabled && !trace().lost && trace().fault == fault_t::none);
    if (test != "n7_publish" && !test.starts_with("n7_live_"))
        s.unchanged();
    CHECK(os_store_free(&s.store) == OS_OK && !s.store && os_store_free(&s.store) == OS_OK);
    CHECK(H5close() >= 0);
}
