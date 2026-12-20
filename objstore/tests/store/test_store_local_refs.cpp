#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "objstore/local_store.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using objstore_test::scratch_dir_t;
namespace fs = std::filesystem;
using body_t = std::array<std::byte, 80>;

// Assemble the wire fields directly, independently of the ref codec and typed I/O.
body_t
body(unsigned generation)
{
    body_t bytes{};
    std::memcpy(bytes.data(), "H5OSREF1", 8);
    bytes[8] = std::byte{1};
    std::fill_n(bytes.begin() + 12, 32, std::byte{0x42});
    std::fill_n(bytes.begin() + 44, 16, static_cast<std::byte>(generation));
    std::fill_n(bytes.begin() + 60, 16, std::byte{0x19});
    const auto crc = crc32c(std::span(bytes).first(76));
    for (unsigned i = 0; i < 4; ++i)
        bytes[76 + i] = static_cast<std::byte>(crc >> (8 * i));
    return bytes;
}

bool
fails(const auto &result, errc_t code)
{
    return !result && result.error().code == code;
}

bool
failed_pre_cas(const put_ref_result_t &result, errc_t code)
{
    return result.outcome == cas_outcome_t::failed_pre_cas && result.err == code &&
           result.version_token.empty();
}

bool
lost(const put_ref_result_t &result)
{
    return result.outcome == cas_outcome_t::lost && result.err == errc_t::precondition_failed &&
           result.version_token.empty();
}

std::string
put(local_store_t &store, std::string_view branch, const body_t &bytes,
    const ref_condition_t &condition = if_none_match_star_t{})
{
    const auto result = store.put_ref(branch, bytes, condition);
    CHECK(result.outcome == cas_outcome_t::ok && result.err == errc_t::ok);
    CHECK(!result.version_token.empty());
    return result.version_token;
}

std::string
get(local_store_t &store, std::string_view branch, const body_t &bytes)
{
    const auto ref = store.get_ref(branch).value();
    CHECK(std::ranges::equal(ref.body, bytes));
    CHECK(!ref.version_token.empty());
    return ref.version_token;
}

void
make_file(const fs::path &path, off_t size)
{
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    const int rc = ::ftruncate(fd, size);
    CHECK(::close(fd) == 0);
    CHECK(rc == 0);
}

void
check_counter(const fs::path &root, std::uint64_t last_seq)
{
    const auto  path = root / ".meta/token_seq";
    struct stat st {};
    CHECK(::lstat(path.c_str(), &st) == 0);
    CHECK(S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_size == 20);
    std::array<std::byte, 20> record{};
    const int                 fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    CHECK(fd >= 0);
    const auto n = ::read(fd, record.data(), record.size());
    CHECK(::close(fd) == 0);
    CHECK(n == 20);
    CHECK(std::memcmp(record.data(), "H5OSSEQ1", 8) == 0);
    for (unsigned i = 0; i < 8; ++i)
        CHECK(record[8 + i] == static_cast<std::byte>(last_seq >> (8 * i)));
    const auto crc = crc32c(std::span(record).first(16));
    for (unsigned i = 0; i < 4; ++i)
        CHECK(record[16 + i] == static_cast<std::byte>(crc >> (8 * i)));
}

using clock_t = std::chrono::steady_clock;

struct pipe_t {
    int reader, writer;

    pipe_t()
    {
        int ends[2];
        CHECK(::pipe2(ends, O_CLOEXEC | O_NONBLOCK) == 0);
        reader = ends[0];
        writer = ends[1];
    }

    pipe_t(const pipe_t &)            = delete;
    pipe_t &operator=(const pipe_t &) = delete;

    static void
    close_end(int &fd)
    {
        if (fd >= 0)
            ::close(std::exchange(fd, -1));
    }

    ~pipe_t()
    {
        close_end(reader);
        close_end(writer);
    }

    // Each write is a single small message to an otherwise empty pipe (or two
    // one-byte barrier notifications). Never block on a failed peer.
    void
    send(std::string_view bytes) const
    {
        CHECK(::write(writer, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    }

    std::string
    receive(std::size_t size, clock_t::time_point deadline) const
    {
        std::string bytes(size, '\0');
        std::size_t done = 0;
        while (done < size) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - clock_t::now());
            CHECK(left.count() > 0);
            pollfd    pfd{reader, POLLIN, 0};
            const int rc = ::poll(&pfd, 1, static_cast<int>(left.count()));
            if (rc < 0 && errno == EINTR)
                continue;
            CHECK(rc > 0 && (pfd.revents & POLLIN));
            const auto n = ::read(reader, bytes.data() + done, size - done);
            if (n < 0 && errno == EINTR)
                continue;
            CHECK(n > 0);
            done += static_cast<std::size_t>(n);
        }
        return bytes;
    }
};

struct children_t {
    pid_t pids[2]{-1, -1};

    ~children_t()
    {
        for (auto pid : pids)
            if (pid > 0)
                ::kill(pid, SIGKILL);
        for (auto pid : pids)
            if (pid > 0)
                while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
                }
    }

    void
    wait(clock_t::time_point deadline)
    {
        while (pids[0] > 0 || pids[1] > 0) {
            CHECK(clock_t::now() < deadline);
            for (auto &pid : pids) {
                if (pid <= 0)
                    continue;
                int        status = 0;
                const auto rc     = ::waitpid(pid, &status, WNOHANG);
                if (rc == 0 || (rc < 0 && errno == EINTR))
                    continue;
                if (rc == pid || (rc < 0 && errno == ECHILD))
                    pid = -1;
                CHECK(rc > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
            }
            if (pids[0] > 0 || pids[1] > 0)
                ::poll(nullptr, 0, 1);
        }
    }
};

void
test_concurrent_first_open()
{
    const scratch_dir_t        dir("local_first_open");
    const local_store_config_t cfg{dir.lineage_root(), dir.external_root(), true};
    CHECK(!fs::exists(cfg.lineage_root));
    CHECK(std::signal(SIGPIPE, SIG_IGN) != SIG_ERR);
    pipe_t     ready, gate[2], token;
    children_t children;
    const auto deadline = clock_t::now() + std::chrono::seconds(10);
    for (int i = 0; i < 2; ++i) {
        const auto pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            pipe_t::close_end(ready.reader);
            pipe_t::close_end(gate[i].writer);
            pipe_t::close_end(gate[1 - i].reader);
            pipe_t::close_end(gate[1 - i].writer);
            pipe_t::close_end(i == 0 ? token.reader : token.writer);
            const int rc = objstore_test::run_test_main([&] {
                ready.send("R");
                CHECK(gate[i].receive(1, deadline) == "G");
                const auto store = local_store_t::open(cfg).value();
                ready.send("O");
                CHECK(gate[i].receive(1, deadline) == "W");
                if (i == 0) {
                    const auto e0 = put(*store, "b0", body(1));
                    CHECK(e0.size() <= 255);
                    token.send(std::string(1, static_cast<char>(e0.size())) + e0);
                }
                else {
                    const auto size = static_cast<unsigned char>(token.receive(1, deadline)[0]);
                    const auto e0   = token.receive(size, deadline);
                    CHECK(get(*store, "b0", body(1)) == e0);
                    CHECK(put(*store, "b1", body(2)) != e0);
                }
            });
            pipe_t::close_end(ready.writer);
            pipe_t::close_end(gate[i].reader);
            pipe_t::close_end(i == 0 ? token.writer : token.reader);
            ::_exit(rc); // Do not run the parent's child guard or scratch cleanup.
        }
        children.pids[i] = pid;
        pipe_t::close_end(gate[i].reader);
        pipe_t::close_end(i == 0 ? token.writer : token.reader);
    }
    pipe_t::close_end(ready.writer);
    CHECK(ready.receive(2, deadline) == "RR");
    for (auto &g : gate)
        g.send("G");
    // Neither open is paused. Inspect the initial link before any ref update
    // replaces the counter, without assuming which process installed it.
    CHECK(ready.receive(2, deadline) == "OO");
    check_counter(cfg.lineage_root, 0);
    CHECK(fs::is_empty(cfg.lineage_root / ".tmp"));
    for (auto &g : gate)
        g.send("W");
    children.wait(deadline);
    check_counter(cfg.lineage_root, 2);
    CHECK(fs::is_empty(cfg.lineage_root / ".tmp"));
}

void
make_layout(const fs::path &root)
{
    for (const auto *path : {"refs", "packs", "nodes", "commits", ".tmp", ".meta/tokens"})
        fs::create_directories(root / path);
}

void
test_empty_layout()
{
    const scratch_dir_t dir("local_empty");
    const auto          root = dir.lineage_root();
    CHECK(fails(local_store_t::open({root, dir.external_root(), false}), errc_t::not_found));
    CHECK(!fs::exists(root));
    make_layout(root);
    CHECK(fails(local_store_t::open({root, dir.external_root(), false}), errc_t::not_found));
    const auto  layout = fs::recursive_directory_iterator(root);
    std::size_t count  = 0;
    for (const auto &entry : layout) {
        CHECK(entry.is_directory());
        ++count;
    }
    CHECK(count == 7); // Five top-level data/staging directories, .meta and .meta/tokens.
    CHECK(local_store_t::open({root, dir.external_root(), true}));
    check_counter(root, 0);
    CHECK(fs::is_empty(root / ".tmp"));
    CHECK(local_store_t::open({root, dir.external_root(), false}));
}

void
test_leftover_stage()
{
    const scratch_dir_t dir("local_staged");
    const auto          root   = dir.lineage_root();
    const auto          staged = root / ".tmp/tmp.123.456";
    make_layout(root);
    make_file(staged, 17);
    CHECK(local_store_t::open({root, dir.external_root(), true}));
    check_counter(root, 0);
    CHECK(fs::file_size(staged) == 17);
    CHECK(std::distance(fs::directory_iterator(root / ".tmp"), fs::directory_iterator{}) == 1);
}

void
test_counterless_data()
{
    for (std::string_view subdir : {"refs", ".meta/tokens", "packs", "nodes", "commits"}) {
        for (bool missing_meta : {false, true}) {
            if (missing_meta && subdir == ".meta/tokens")
                continue;
            const scratch_dir_t dir("local_no_counter");
            const auto          root = dir.lineage_root();
            make_layout(root);
            if (missing_meta)
                fs::remove_all(root / ".meta");
            const auto entry = root / subdir / "entry";
            make_file(entry, 1);
            for (bool create : {false, true}) {
                CHECK(fails(local_store_t::open({root, dir.external_root(), create}), errc_t::corrupt));
                CHECK(!fs::exists(root / ".meta/token_seq"));
                CHECK(fs::file_size(entry) == 1);
                if (!create) {
                    CHECK(!fs::exists(root / ".lock"));
                    CHECK(fs::exists(root / ".meta") == !missing_meta);
                }
            }
        }
    }
}

void
test_lineage_replacement()
{
    const scratch_dir_t        dir("local_ref_replacement");
    const auto                 root  = dir.lineage_root();
    const auto                 moved = root.parent_path() / "original";
    const local_store_config_t cfg{root, dir.external_root()};
    const auto                 original = local_store_t::open(cfg).value();
    const auto                 token    = put(*original, "main", body(1));
    fs::rename(root, moved);
    CHECK(fails(original->get_ref("main"), errc_t::corrupt));
    CHECK(failed_pre_cas(original->put_ref("new", body(2), if_none_match_star_t{}), errc_t::corrupt));

    const auto replacement = local_store_t::open(cfg).value();
    const auto other_token = put(*replacement, "main", body(2));
    CHECK(failed_pre_cas(original->put_ref("main", body(3), if_match_t{other_token}), errc_t::io_error));
    CHECK(get(*replacement, "main", body(2)) == other_token);
    // A read of an unbound ref would itself mutate the replacement by repair.
    CHECK(fs::remove(root / ".meta/tokens/main"));
    CHECK(fails(original->get_ref("main"), errc_t::io_error));
    CHECK(!fs::exists(root / ".meta/tokens/main"));
    CHECK(failed_pre_cas(original->put_ref("new", body(3), if_none_match_star_t{}), errc_t::io_error));
    for (const auto &path : {root, moved}) {
        check_counter(path, 1);
        CHECK(!fs::exists(path / "refs/new"));
        CHECK(fs::is_empty(path / ".tmp"));
    }
    fs::rename(root, root.parent_path() / "replacement");
    fs::rename(moved, root);
    CHECK(get(*original, "main", body(1)) == token);

    // The directory still matches, but the instance no longer locks its .lock.
    fs::rename(root / ".lock", root / "old_lock");
    make_file(root / ".lock", 0);
    CHECK(fails(original->get_ref("main"), errc_t::io_error));
    CHECK(failed_pre_cas(original->put_ref("main", body(3), if_match_t{token}), errc_t::io_error));
    check_counter(root, 1);
    CHECK(fs::is_empty(root / ".tmp"));
    fs::rename(root / "old_lock", root / ".lock");
    CHECK(get(*original, "main", body(1)) == token);
}

void
test_deleted_counter()
{
    const scratch_dir_t dir("local_deleted_counter");
    const auto          root  = dir.lineage_root();
    const auto          store = local_store_t::open({root, dir.external_root()}).value();
    const auto          token = put(*store, "main", body(1));
    CHECK(fs::remove(root / ".meta/token_seq"));
    CHECK(fails(store->get_ref("main"), errc_t::corrupt));
    CHECK(failed_pre_cas(store->put_ref("main", body(2), if_match_t{token}), errc_t::corrupt));
    CHECK(failed_pre_cas(store->put_ref("new", body(2), if_none_match_star_t{}), errc_t::corrupt));
    CHECK(!fs::exists(root / ".meta/token_seq"));
    CHECK(fs::is_empty(root / ".tmp"));
}

void
test_conditional_refs()
{
    const scratch_dir_t dir("local_cas");
    const auto          root    = dir.lineage_root();
    const auto          store   = local_store_t::open({root, dir.external_root()}).value();
    const auto          binding = root / ".meta/tokens/main";
    const auto          a = body(1), b = body(2);
    CHECK(fails(store->get_ref("main"), errc_t::not_found));
    const auto e0 = put(*store, "main", a);
    CHECK(fs::file_size(root / "refs/main") == 80);
    CHECK(fs::file_size(binding) == 60);
    CHECK(lost(store->put_ref("main", b, if_none_match_star_t{})));
    CHECK(get(*store, "main", a) == e0);
    CHECK(lost(store->put_ref("absent", a, if_match_t{e0})));
    CHECK(fails(store->get_ref("absent"), errc_t::not_found));

    const auto e1 = put(*store, "main", b, if_match_t{e0});
    CHECK(e1 != e0);
    CHECK(lost(store->put_ref("main", a, if_match_t{e0})));
    CHECK(get(*store, "main", b) == e1);
    const auto e2 = put(*store, "main", b, if_match_t{e1});
    CHECK(e2 != e0 && e2 != e1);
    CHECK(lost(store->put_ref("main", a, if_match_t{e1})));
    CHECK(get(*store, "main", b) == e2);

    CHECK(fs::remove(binding));
    const auto e3 = get(*store, "main", b);
    CHECK(e3 != e0 && e3 != e1 && e3 != e2);
    CHECK(fs::file_size(binding) == 60);
    CHECK(lost(store->put_ref("main", a, if_match_t{e2})));
    CHECK(get(*store, "main", b) == e3);
    CHECK(fs::is_empty(root / ".tmp"));
}

void
test_limits()
{
    const scratch_dir_t dir("local_ref_limits");
    const auto          root  = dir.lineage_root();
    const auto          store = local_store_t::open({root, dir.external_root()}).value();
    const std::string   branch(255, 'x');
    const auto          token = put(*store, branch, body(1));
    CHECK(fs::file_size(root / ".meta/tokens" / branch) == 60);
    CHECK(get(*store, branch, body(1)) == token);
    CHECK(fails(store->get_ref(branch + "x"), errc_t::invalid_argument));
    CHECK(failed_pre_cas(store->put_ref(branch + "x", body(1), if_none_match_star_t{}),
                         errc_t::invalid_argument));

    for (auto size : {81, 1 << 20}) {
        const auto name = "oversized" + std::to_string(size);
        const auto path = root / "refs" / name;
        make_file(path, size);
        CHECK(fails(store->get_ref(name), errc_t::corrupt));
        CHECK(failed_pre_cas(store->put_ref(name, body(1), if_none_match_star_t{}), errc_t::corrupt));
        CHECK(failed_pre_cas(store->put_ref(name, body(1), if_match_t{token}), errc_t::corrupt));
        CHECK(fs::file_size(path) == static_cast<std::uintmax_t>(size));
        CHECK(!fs::exists(root / ".meta/tokens" / name));
        CHECK(fs::is_empty(root / ".tmp"));
    }

    // A missing staging directory distinguishes validation before staging from
    // staging followed by cleanup. Valid input must reach that directory.
    const std::array<std::byte, 81> oversized{};
    for (bool missing_tmp : {false, true}) {
        if (missing_tmp)
            CHECK(fs::remove(root / ".tmp"));
        for (auto size : {0u, 81u}) {
            const auto bytes = std::span(oversized).first(size);
            CHECK(failed_pre_cas(store->put_ref("new", bytes, if_none_match_star_t{}),
                                 errc_t::invalid_argument));
            CHECK(failed_pre_cas(store->put_ref(branch, bytes, if_match_t{token}), errc_t::invalid_argument));
        }
        CHECK(!fs::exists(root / "refs/new"));
        CHECK(get(*store, branch, body(1)) == token);
    }
    CHECK(failed_pre_cas(store->put_ref("new", body(1), if_none_match_star_t{}), errc_t::corrupt));
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_concurrent_first_open();
        test_empty_layout();
        test_leftover_stage();
        test_counterless_data();
        test_lineage_replacement();
        test_deleted_counter();
        test_conditional_refs();
        test_limits();
    });
}
