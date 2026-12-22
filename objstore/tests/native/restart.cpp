#include "test_map.h"
#include <cstdlib>
#include <fstream>
#include <set>

extern "C" {
#include <sys/pidfd.h>
}

#include "objstore/local_store.hpp"
#include "replay.hpp"
#include "restart.hpp"
#include "test_binding.hpp"
#include "store_test_process.hpp"

namespace restart {
namespace fs = std::filesystem;
using namespace objstore_test;
namespace {
os_info_t
info(os_txn_t *t)
{
    os_info_t i;
    CHECK(os_info(t, &i) == OS_OK && i.serial);
    return i;
}

os_txn_t *
begin(os_store_t *store, os_mode_t mode, const char *selector, const char *branch = nullptr)
{
    os_txn_t *t{};
    CHECK(test_begin(store, mode, selector, branch, branch ? nullptr : "logical.h5", 0, &t) == OS_OK);
    CHECK(info(t).state == OS_READY);
    return t;
}

// Use a fresh pin's observed GET rather than opening another local store or reaching
// through the opaque adapter handle. The token belongs to this exact ref body.
loaded_ref_t
snapshot(os_store_t *store, const char *branch)
{
    trace().phase  = "snapshot";
    auto         t = begin(store, OS_BRANCH, branch);
    auto         i = info(t);
    loaded_ref_t result;
    for (const auto &r : trace().requests)
        if (r.serial == i.serial && r.op == "get_ref") {
            CHECK(result.version_token.empty() && r.key == branch && !r.version.empty());
            result = {decode_ref(r.bytes).value(), r.version};
        }
    CHECK(!result.version_token.empty() && format_hex64(result.head.tip_commit_id) == i.pin);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    return result;
}

void
unchanged(const loaded_ref_t &before, const loaded_ref_t &after)
{
    CHECK(before.head == after.head && before.version_token == after.version_token);
}

os_info_t
publish(os_txn_t *&t, const char *branch, bool fork, bool lost)
{
    trace().phase = "decide";
    CHECK(os_decide(t, 1) == OS_OK);
    trace().phase = "publish";
    CHECK(os_publish(t) == (lost ? OS_LOST : OS_OK));
    auto i = info(t);
    CHECK(i.state == (lost ? OS_DEFEATED : OS_PUBLISHED));
    auto count = trace().requests.size();
    CHECK(os_publish(t) == OS_REFUSED && trace().requests.size() == count);
    CHECK(os_free(&t) == OS_OK && !t);
    check_publication(i, branch, fork, lost);
    return i;
}

void
fork_at(os_store_t *store, const fixture_t &s, const char *branch, bool duplicate = false)
{
    trace().phase = "fork";
    auto t        = begin(store, OS_FORK, s.id().c_str(), branch);
    CHECK(info(t).pin == s.id());
    publish(t, branch, true, duplicate);
}

constexpr hsize_t span_bytes = page * k_node_fanout_m1;

struct file_t {
    os_txn_t *txn;
    hid_t     file, data;
    uint64_t  serial;
    file_t(os_store_t *store, os_mode_t mode, const char *selector, const std::string &pin,
           hsize_t alignment = 0)
    {
        trace().phase = "begin";
        txn           = begin(store, mode, selector);
        serial        = info(txn).serial;
        CHECK(info(txn).pin == pin);
        trace().phase = "open";
        auto p        = H5Pcreate(H5P_FILE_ACCESS);
        CHECK(p >= 0 && H5Pset_cache(p, 0, 0, 0, 0.0) >= 0 && H5Pset_page_buffer_size(p, 0, 0, 0) >= 0);
        if (alignment)
            CHECK(H5Pset_alignment(p, alignment, alignment) >= 0);
        CHECK(H5Pset_fapl_objstore(p, txn) >= 0 && os_open(txn, p, &file) == OS_OK);
        CHECK(H5Pclose(p) >= 0 && info(txn).attachments == 1);
        data = H5Dopen2(file, "data", H5P_DEFAULT);
        CHECK(data >= 0);
    }
    file_t(const file_t &)            = delete;
    file_t &operator=(const file_t &) = delete;

    void
    close()
    {
        trace().phase = "close";
        CHECK(H5Dclose(data) >= 0 && os_close(txn) == OS_OK);
        CHECK(info(txn).state == OS_CLOSED && !info(txn).attachments);
    }
    void
    finish_reader(int32_t expected)
    {
        trace().phase = "verify";
        verify_dataset(data, expected);
        close();
        CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
        for (const auto &r : trace().requests)
            if (r.serial == serial)
                CHECK(!r.op.starts_with("put_"));
    }
    edit_t
    finish_edit(const char *branch, int32_t value, string_view test, bool lost = false)
    {
        close();
        return {publish(txn, branch, false, lost), branch, value, test};
    }
};

void
stage(os_store_t *store, const fixture_t &s, file_t &file, const char *branch, int32_t value)
{
    const auto before = snapshot(store, branch);
    CHECK(before.head.tip_commit_id == s.root.head.tip_commit_id);
    const auto checkpoint = trace().requests.size();
    trace().phase         = "stage";
    CHECK(H5Fflush(file.file, H5F_SCOPE_GLOBAL) >= 0);
    check_stage(file.serial, s, value);
    unchanged(before, snapshot(store, branch));
    check_read(file.serial, file.data, s, value, true);
    unchanged(before, snapshot(store, branch));
    CHECK(info(file.txn).state == OS_ACTIVE);
    for (size_t j = checkpoint; j < trace().requests.size(); ++j)
        CHECK(trace().requests[j].op != "put_ref");
}

std::chrono::seconds
child_timeout()
{
    const char *instrumented = std::getenv("OBJSTORE_NATIVE_RESTART_INSTRUMENTED");
    if (!instrumented)
        return std::chrono::seconds(15);
    CHECK(string_view(instrumented) == "1");
    return std::chrono::seconds(120);
}

using edits_t = std::vector<edit_t>;
edits_t
isolation(os_store_t *store, const fixture_t &s, string_view test, fd_t ready, fd_t resume)
{
    auto   id = s.id();
    file_t root(store, OS_COMMIT, id.c_str(), id);
    check_read(root.serial, root.data, s, original);
    fork_at(store, s, "left");
    fork_at(store, s, "right");
    auto       prior = snapshot(store, "left");
    const auto other = snapshot(store, "right");
    CHECK(prior.head.incarnation != other.head.incarnation &&
          prior.head.incarnation != s.root.head.incarnation);
    CHECK(other.head.incarnation != s.root.head.incarnation);
    fork_at(store, s, "left", true);
    unchanged(prior, snapshot(store, "left"));
    file_t held(store, OS_BRANCH, "left", id);
    check_read(held.serial, held.data, s, original);
    file_t             left(store, OS_UPDATE, "left", id), right(store, OS_UPDATE, "right", id);
    file_t             stale(store, OS_UPDATE, "left", id);
    std::set<uint64_t> live{root.serial, held.serial, left.serial, right.serial, stale.serial};
    CHECK(live.size() == 5);
    if (test == "n1_flush") {
        trace().phase = "interim";
        write_value(left.data, interim);
        write_value(right.data, interim);
        stage(store, s, left, "left", interim);
        stage(store, s, right, "right", interim);
    }
    trace().phase = "edit";
    write_value(left.data, left_value);
    write_value(right.data, right_value);
    write_value(stale.data, -404);
    CHECK(read_value(left.data) == left_value && read_value(right.data) == right_value);
    edits_t edits;
    edits.push_back(left.finish_edit("left", left_value, test));
    unchanged(other, snapshot(store, "right"));
    edits.push_back(right.finish_edit("right", right_value, test));
    const auto winner    = snapshot(store, "left");
    const auto right_tip = snapshot(store, "right");
    CHECK(right_tip.version_token != other.version_token &&
          right_tip.head.incarnation == other.head.incarnation);
    CHECK(winner.version_token != prior.version_token && winner.head.incarnation == prior.head.incarnation);
    edits.push_back(stale.finish_edit("left", -404, "n1_strict", true));
    unchanged(winner, snapshot(store, "left"));
    unchanged(s.root, snapshot(store, "main"));
    check_read(root.serial, root.data, s, original);
    check_read(held.serial, held.data, s, original);
    file_t fresh(store, OS_BRANCH, "left", edits[0].info.attempted);
    fresh.finish_reader(left_value);
    // Both old readers are still attached during the other executable's entire run.
    ready.send('R');
    CHECK(resume.receive<char>(steady_clock::now() + child_timeout()) == 'D');
    held.finish_reader(original);
    root.finish_reader(original);
    return edits;
}

void
aligned_replay(os_store_t *store, const fixture_t &s)
{
    fork_at(store, s, "aligned");
    file_t writer(store, OS_UPDATE, "aligned", s.id(), span_bytes);
    auto   space = H5Screate_simple(1, &span_bytes, nullptr);
    CHECK(space >= 0);
    auto d = H5Dcreate2(writer.file, "span", H5T_STD_U8LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(d >= 0 && H5Sclose(space) >= 0);
    nt::bytes_t payload(span_bytes);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = std::byte(1 + i % 251);
    CHECK(H5Dwrite(d, H5T_NATIVE_UCHAR, H5S_ALL, H5S_ALL, H5P_DEFAULT, payload.data()) >= 0);
    const auto offset = H5Dget_offset(d);
    CHECK(offset != HADDR_UNDEF && offset && offset % span_bytes == 0 && H5Dclose(d) >= 0);
    writer.close();
    // The small-edit publication helper expects exactly one node.
    CHECK(os_decide(writer.txn, 1) == OS_OK && os_publish(writer.txn) == OS_OK);
    const auto published = info(writer.txn);
    CHECK(published.state == OS_PUBLISHED && os_free(&writer.txn) == OS_OK);
    auto backend = local_store_t::open({fs::absolute("lineage"), fs::absolute("external"), false}).value();
    const auto child = read_commit(*backend, published.attempted).value();
    CHECK(child.height == 2 && child.page_log2 == 12);
    const auto root =
        read_node_with_extents(*backend, format_hex64(child.root_node_id), child.page_log2).value();
    const auto map    = std::getenv("OBJSTORE_TEST_MAP");
    const bool hybrid = map && string_view(map) == "hybrid";
    const auto kind   = root.slots.at(offset / span_bytes).kind;
    CHECK(kind == (hybrid ? slot_kind_t::native_extent : slot_kind_t::child));
    const auto result = replay::check(trace(), writer.serial, *backend, s.root.head.tip_commit_id,
                                      contents(base_path), parse_hex64(published.attempted).value());
    CHECK(result.image.size() >= offset + span_bytes);
    CHECK(std::ranges::equal(payload, std::span(result.image).subspan(offset, span_bytes)));
}

edits_t
staging(os_store_t *store, const fixture_t &s, string_view test, const char *self)
{
    const bool  abandon = test == "n3_exit";
    const char *branch  = abandon ? "main" : "left";
    if (!abandon)
        fork_at(store, s, branch);
    file_t writer(store, OS_UPDATE, branch, s.id());
    trace().phase = "edit";
    write_value(writer.data, interim);
    write_value(writer.data, left_value);
    stage(store, s, writer, branch, left_value);
    if (abandon) {
        // No HDF5 atexit handler, close, abort, or publication.
        CHECK(!trace().lost);
        std::fflush(stdout);
        execl(self, self, "discard", nullptr);
        CHECK(false);
    }
    auto edit = writer.finish_edit(branch, left_value, test);
    aligned_replay(store, s);
    return {edit};
}

using replay::exported;

// The native store has been freed. Keep the complete process trace through publish,
// even for interleaved sessions and the defeated writer's unreachable child.
void
inspect(const fixture_t &s, const edits_t &edits, string_view test, bool restart)
{
    auto store = local_store_t::open({fs::absolute("lineage"), fs::absolute("external"), false}).value();
    unchanged(s.root, read_ref(*store, "main").value());
    const auto parent = contents(base_path);
    const auto root   = read_commit(*store, s.id()).value();
    CHECK(root.base && root.base->size == s.length && parent.size() == s.length);
    CHECK(root.base->sha256 == sha256(parent).value() &&
          exported(*store, s.root.head.tip_commit_id) == parent);
    for (const auto &edit : edits) {
        const auto id    = parse_hex64(edit.info.attempted).value();
        const auto child = read_commit(*store, edit.info.attempted).value();
        CHECK(child.parent_id == s.root.head.tip_commit_id && child.branch == edit.branch);
        CHECK(child.eof == s.length && child.base_limit == s.length);
        const auto result =
            replay::check(trace(), edit.info.serial, *store, s.root.head.tip_commit_id, parent, id);
        CHECK(result.fixups.empty());
        const auto &output = result.image;
        check_edit(trace(), edit, *store, s, parent, output);
        const auto tip = read_ref(*store, edit.branch).value().head.tip_commit_id;
        CHECK((tip == id) == (edit.info.state == OS_PUBLISHED));
        if (edit.info.state == OS_PUBLISHED) {
            std::ofstream record(edit.branch + ".published");
            record << edit.info.attempted << ' ' << sha256_hex(output).value() << '\n';
            record.close();
            CHECK(record);
        }
    }
    if (restart)
        std::printf("verified root id=%s SHA-256=%s size=%zu and original ref token\n", s.id().c_str(),
                    sha256_hex(parent).value().c_str(), parent.size());
    if (!restart || test == "n3_exit")
        return;
    for (const char *branch : {"left", "right"}) {
        if (test == "n3_staged" && string_view(branch) == "right")
            break;
        std::string   id, digest;
        std::ifstream record(std::string(branch) + ".published");
        CHECK(record >> id >> digest);
        const auto tip = read_ref(*store, branch).value().head.tip_commit_id;
        CHECK(format_hex64(tip) == id &&
              read_commit(*store, id).value().parent_id == s.root.head.tip_commit_id);
        auto output = exported(*store, tip);
        CHECK(output.size() == s.length && sha256_hex(output).value() == digest);
        auto          path = std::string(branch) + "-export.h5";
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(output.data()), output.size());
        out.close();
        CHECK(out);
        const auto expected = string_view(branch) == "left" ? left_value : right_value;
        verify_sec2(path.c_str(), expected);
        reference_edit(branch, expected, test);
        std::printf("verified %s id=%s export=%s sec2 value=%d\n", branch, id.c_str(), digest.c_str(),
                    int(expected));
    }
}

void
verify(os_store_t *store, const fixture_t &s, string_view test, bool concurrent)
{
    file_t root(store, OS_COMMIT, s.id().c_str(), s.id());
    check_read(root.serial, root.data, s, original);
    root.finish_reader(original);
    unchanged(s.root, snapshot(store, "main"));
    if (concurrent || test == "n3_exit") {
        file_t main(store, OS_BRANCH, "main", s.id());
        main.finish_reader(original);
        return;
    }
    for (const char *branch : {"left", "right"}) {
        if (test == "n3_staged" && string_view(branch) == "right")
            break;
        const auto tip = snapshot(store, branch).head.tip_commit_id;
        CHECK(tip != s.root.head.tip_commit_id);
        file_t  reader(store, OS_BRANCH, branch, format_hex64(tip));
        int32_t expected = string_view(branch) == "left" ? left_value : right_value;
        reader.finish_reader(expected);
    }
}

// The store tests' children_t has a fixed deadline. Keep the instrumented budget
// local to this executable and wait for exit events without delaying the protocol.
class child_t {
    pid_t pid;

  public:
    explicit child_t(auto fn) : pid(fork())
    {
        CHECK(pid >= 0);
        if (pid == 0)
            _exit(run_test_main(fn));
    }
    child_t(const child_t &)            = delete;
    child_t &operator=(const child_t &) = delete;
    ~child_t()
    {
        if (pid > 0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
    }

    void
    wait(deadline_t deadline)
    {
        fd_t   exited(pidfd_open(pid, 0));
        pollfd event{exited.fd, POLLIN, 0};
        for (;;) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - steady_clock::now());
            CHECK(left.count() > 0);
            const int rc = poll(&event, 1, static_cast<int>(left.count()));
            if (rc < 0 && errno == EINTR)
                continue;
            CHECK(rc > 0 && (event.revents & POLLIN));
            CHECK(steady_clock::now() < deadline);
            int        status = 0;
            const auto result = waitpid(pid, &status, WNOHANG);
            if (result < 0 && errno == EINTR)
                continue;
            if (result == pid || (result < 0 && errno == ECHILD))
                pid = 0;
            CHECK(result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
            return;
        }
    }
};

void
coordinate(const char *self, const char *test)
{
    scratch_dir_t dir(test);
    auto          path     = dir.external_root().parent_path();
    const auto    deadline = steady_clock::now() + child_timeout();
    CHECK(std::signal(SIGPIPE, SIG_IGN) != SIG_ERR);
    pipe_t     ready, resume;
    const bool sync = string_view(test).starts_with("n1_");
    auto       run  = [&](const char *role, bool writer = false) {
        return child_t([&] {
            if (writer && sync) {
                CHECK(fcntl(ready.writer.fd, F_SETFD, 0) == 0 && fcntl(resume.reader.fd, F_SETFD, 0) == 0);
                execl(self, self, test, role, path.c_str(), std::to_string(ready.writer.fd).c_str(),
                             std::to_string(resume.reader.fd).c_str(), nullptr);
            }
            else
                execl(self, self, test, role, path.c_str(), nullptr);
            CHECK(false);
        });
    };
    auto writer = run("writer", true);
    if (sync) {
        auto message = ready.take_reader(), release = resume.take_writer();
        CHECK(message.receive<char>(deadline) == 'R');
        run("concurrent").wait(deadline);
        release.send('D');
    }
    writer.wait(deadline);
    run("restart").wait(deadline);
}
} // namespace
} // namespace restart

int
main(int argc, char **argv)
{
    using namespace restart;
    return run_test_main([&] {
        CHECK(argc == 2 || argc == 4 || argc == 6);
        string_view test = argv[1];
        if (test == "discard")
            return;
        const bool bytes = test == "n3_shrink_mapped" || test == "n3_shrink_base" ||
                           test == "n3_slack_truncate" || test == "n3_slack_write";
        CHECK(bytes || test == "n1_strict" || test == "n1_flush" || test == "n3_staged" || test == "n3_exit");
        if (argc == 2)
            return coordinate(fs::absolute(argv[0]).c_str(), argv[1]);
        fs::current_path(argv[3]);
        string_view role = argv[2];
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        std::printf("%s %s pid=%d\n", argv[1], argv[2], int(getpid()));
        CHECK(H5open() >= 0);
        if (bytes) {
            CHECK(role == "writer" || role == "restart");
            synthetic(test, role == "writer");
            CHECK(H5close() >= 0);
            return;
        }
        auto        s = role == "writer" ? setup() : load();
        os_store_t *store{};
        CHECK(os_store_open(fs::absolute("lineage").c_str(), fs::absolute("external").c_str(), &store) ==
              OS_OK);
        if (role == "writer")
            CHECK(objstore_test::bind_native(store, ".") == OS_OK);
        trace().enabled = true;
        edits_t edits;
        if (role == "writer" && test.starts_with("n1_")) {
            CHECK(argc == 6);
            edits = isolation(store, s, test, fd_t(std::stoi(argv[4])), fd_t(std::stoi(argv[5])));
        }
        else if (role == "writer")
            edits = staging(store, s, test, argv[0]);
        else {
            CHECK(role == "restart" || role == "concurrent");
            verify(store, s, test, role == "concurrent");
        }
        CHECK(os_store_free(&store) == OS_OK && !trace().lost);
        inspect(s, edits, test, role == "restart");
        CHECK(H5close() >= 0);
    });
}
