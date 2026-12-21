#include <algorithm>
#include <array>
#include <csignal>
#include <filesystem>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "objstore/local_store.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using objstore_test::scratch_dir_t;
namespace fs = std::filesystem;

const std::string id(64, 'a'); // Raw keys need not be the digest of the payload.

bool
fails(const auto &result, errc_t code)
{
    return !result && result.error().code == code;
}

void
make_file(const fs::path &path, std::string_view bytes)
{
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    const auto written = ::write(fd, bytes.data(), bytes.size());
    CHECK(::close(fd) == 0);
    CHECK(written == static_cast<ssize_t>(bytes.size()));
}

void
test_roots()
{
    const scratch_dir_t dir("local_roots");
    const auto          root = dir.lineage_root();
    const auto          ext  = dir.external_root();
    CHECK(fails(local_store_t::open({root, {}}), errc_t::invalid_argument));
    CHECK(fails(local_store_t::open({{}, ext}), errc_t::invalid_argument));
    CHECK(fails(local_store_t::open({ext / "absent", ext}), errc_t::invalid_argument));
    CHECK(!fs::exists(ext / "absent"));

    fs::create_directories(root / "inside");
    const auto link = ext / "alias";
    for (const auto &overlap : {root, root.parent_path(), root / "inside"}) {
        CHECK(fails(local_store_t::open({root, overlap}), errc_t::invalid_argument));
        fs::create_directory_symlink(overlap, link);
        CHECK(fails(local_store_t::open({root, link}), errc_t::invalid_argument));
        CHECK(fs::remove(link));
    }
    CHECK(!fs::exists(root / ".meta"));

    const auto alias = root.parent_path() / "alias";
    fs::create_directory_symlink(root, alias);
    CHECK(fails(local_store_t::open({alias / "././/", ext}), errc_t::io_error));
    CHECK(!fs::exists(root / ".meta"));
    CHECK(fs::remove(alias));
    fs::create_directory_symlink(root / "inside", alias);
    // POSIX resolves alias/.. to root, not to alias's lexical parent.
    CHECK(local_store_t::open({alias / "../new/././/", ext}));
    CHECK(fs::exists(root / "new/.meta/token_seq"));
    CHECK(!fs::exists(alias.parent_path() / "new"));
}

void
test_lineage_replacement()
{
    const scratch_dir_t        dir("local_object_replacement");
    const auto                 root  = dir.lineage_root();
    const auto                 moved = root.parent_path() / "original";
    const local_store_config_t cfg{root, dir.external_root()};
    const auto                 original = local_store_t::open(cfg).value();
    const auto                 kind     = immutable_kind_t::pack;
    fs::rename(root, moved);
    CHECK(fails(original->stat_immutable(kind, id), errc_t::corrupt));
    const auto       replacement = local_store_t::open(cfg).value();
    const std::array data{std::byte{1}};
    CHECK(replacement->put_immutable(kind, id, data).value().created);
    std::array out{std::byte{0xa5}};
    CHECK(fails(original->stat_immutable(kind, id), errc_t::io_error));
    CHECK(fails(original->get_immutable(kind, id, UINT64_MAX), errc_t::io_error));
    CHECK(fails(original->get_immutable_range(kind, id, 0, out), errc_t::io_error));
    CHECK(out[0] == std::byte{0xa5});
    const std::string new_id(64, 'b');
    CHECK(fails(original->put_immutable(kind, new_id, data), errc_t::io_error));
    for (const auto &path : {root, moved}) {
        CHECK(!fs::exists(path / "packs" / new_id));
        CHECK(fs::is_empty(path / ".tmp"));
    }
}

void
test_immutable(immutable_kind_t kind, const std::string &prefix, std::uint64_t oversized)
{
    const scratch_dir_t dir("local_" + prefix);
    const auto          root  = dir.lineage_root();
    const auto          store = local_store_t::open({root, dir.external_root()}).value();
    const std::vector   data{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    const auto          digest =
        parse_hex64("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad").value();
    std::array<std::byte, 2> out{};
    CHECK(fails(store->stat_immutable(kind, id), errc_t::not_found));
    CHECK(fails(store->get_immutable(kind, id, UINT64_MAX), errc_t::not_found));
    CHECK(fails(store->get_immutable_range(kind, id, 1, out), errc_t::not_found));
    CHECK(fs::is_empty(root / ".tmp"));

    for (bool first : {true, false}) {
        const auto receipt = store->put_immutable(kind, id, data).value();
        CHECK(receipt.created == first);
        CHECK(receipt.key == prefix + "/" + id);
        CHECK(receipt.version.empty());
        CHECK(receipt.size == data.size());
        CHECK(receipt.sha256 == digest);
        CHECK(fs::is_empty(root / ".tmp"));
    }
    auto different = data;
    different.back() ^= std::byte{1};
    CHECK(fails(store->put_immutable(kind, id, different), errc_t::conflict));
    CHECK(fs::is_empty(root / ".tmp"));
    CHECK(fails(store->put_immutable(kind, id, std::span(data).first(2)), errc_t::conflict));
    CHECK(fs::is_empty(root / ".tmp"));

    const auto meta = store->stat_immutable(kind, id).value();
    CHECK(meta.size == data.size() && meta.version.empty());
    CHECK(store->get_immutable(kind, id, data.size()) == data);
    CHECK(fails(store->get_immutable(kind, id, data.size() - 1), errc_t::corrupt));
    CHECK(store->get_immutable_range(kind, id, 1, out));
    CHECK(std::ranges::equal(out, std::span(data).subspan(1)));
    CHECK(store->get_immutable_range(kind, id, data.size(), {}));
    CHECK(fails(store->get_immutable_range(kind, id, 2, out), errc_t::short_object));
    CHECK(fails(store->get_immutable_range(kind, id, UINT64_MAX, out), errc_t::invalid_argument));

    const std::string large_id(64, 'b');
    const auto        path = root / prefix / large_id;
    make_file(path, "");
    fs::resize_file(path, oversized);
    CHECK(store->stat_immutable(kind, large_id).value().size == oversized);
    CHECK(fails(store->get_immutable(kind, large_id, UINT64_MAX), errc_t::corrupt));
    CHECK(fs::is_empty(root / ".tmp"));
    CHECK(fs::remove(root / ".tmp"));
    CHECK(fails(store->put_immutable(kind, std::string(64, 'c'), data), errc_t::corrupt));
}

void
check_external_error(local_store_t &store, const external_ref_t &ext, errc_t code)
{
    std::array out{std::byte{0xa5}};
    CHECK(fails(store.stat_external(ext), code));
    CHECK(fails(store.get_external_range(ext, 0, out), code));
    CHECK(out[0] == std::byte{0xa5});
}

void
test_external_binding()
{
    const scratch_dir_t dir("local_binding", false);
    const auto          root = dir.lineage_root();
    const auto          real = root.parent_path() / "ext_real";
    const auto          link = root.parent_path() / "ext_link";
    fs::create_directories(real / "nested");
    make_file(real / "nested/base", "abcd");
    fs::create_directory_symlink(real, link);
    const auto store = local_store_t::open({root, link}).value();
    CHECK(fs::remove(link));
    fs::create_directory_symlink(root, link);
    // Both decoys must exist so re-resolving the symlink would expose data.
    make_file(root / "refs/main", "private");
    make_file(root / "packs" / id, "private");
    check_external_error(*store, {"refs/main", ""}, errc_t::not_found);
    check_external_error(*store, {"packs/" + id, ""}, errc_t::not_found);

    const external_ref_t base{"nested/base", ""};
    const auto           meta = store->stat_external(base).value();
    CHECK(meta.size == 4 && meta.version.empty());
    std::array<std::byte, 2> out{};
    CHECK(store->get_external_range(base, 1, out));
    CHECK(out[0] == std::byte{'b'} && out[1] == std::byte{'c'});
    CHECK(fails(store->get_external_range(base, 3, out), errc_t::short_object));
    CHECK(fs::is_empty(root / ".tmp"));
}

volatile std::sig_atomic_t fifo_timeout = 0;

void
test_external_files()
{
    const scratch_dir_t dir("local_external");
    const auto          ext   = dir.external_root();
    const auto          store = local_store_t::open({dir.lineage_root(), ext}).value();
    fs::create_directory(ext / "nested");
    make_file(ext / "nested/base", "data");
    fs::create_symlink("nested/base", ext / "leaf");
    fs::create_directory_symlink("nested", ext / "intermediate");
    check_external_error(*store, {"nested/missing", ""}, errc_t::not_found);
    check_external_error(*store, {"nested/base", "v1"}, errc_t::unsupported);
    check_external_error(*store, {"leaf", ""}, errc_t::io_error);
    check_external_error(*store, {"intermediate/base", ""}, errc_t::io_error);
    check_external_error(*store, {"nested", ""}, errc_t::io_error);

    CHECK(::mkfifo((ext / "fifo").c_str(), 0600) == 0);
    // Interrupt a blocking open without SA_RESTART. EINTR can itself map to
    // io_error, so check the alarm separately before trying the next call.
    struct sigaction action {};
    action.sa_handler = [](int) { fifo_timeout = 1; };
    CHECK(::sigemptyset(&action.sa_mask) == 0);
    CHECK(::sigaction(SIGALRM, &action, nullptr) == 0);
    const external_ref_t     fifo{"fifo", ""};
    std::array<std::byte, 1> out{};
    ::alarm(5);
    CHECK(fails(store->stat_external(fifo), errc_t::io_error));
    CHECK(!fifo_timeout);
    CHECK(fails(store->get_external_range(fifo, 0, out), errc_t::io_error));
    ::alarm(0);
    CHECK(!fifo_timeout);
    CHECK(fs::is_empty(dir.lineage_root() / ".tmp"));
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_roots();
        test_lineage_replacement();
        test_immutable(immutable_kind_t::pack, "packs", 301'989'953);
        test_immutable(immutable_kind_t::node, "nodes", 12'321);
        test_immutable(immutable_kind_t::commit, "commits", 14'828);
        test_external_binding();
        test_external_files();
    });
}
