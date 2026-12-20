#include <array>
#include <filesystem>

#include <sys/stat.h>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_process.hpp"

namespace {

using namespace objstore;
using namespace objstore_test;
using namespace objstore::test_hooks;
namespace fs = std::filesystem;
using enum fsync_target_t;

using counts_t = std::array<std::uint64_t, 8>;

counts_t
sync_counts()
{
    counts_t counts{};
    for (auto target : {meta, lineage_root, lineage_parent, packs, nodes, commits, refs, tokens})
        counts[static_cast<std::size_t>(target)] = fsync_dir_count(target);
    return counts;
}

void
check_syncs(counts_t before, const counts_t &after, std::initializer_list<fsync_target_t> targets)
{
    for (auto target : targets)
        ++before[static_cast<std::size_t>(target)];
    CHECK(before == after);
}

auto
check_sync_recovery(fsync_target_t target, std::initializer_list<fsync_target_t> retry_syncs,
                    const auto &operation)
{
    const auto count = fsync_dir_count(target);
    fail_next_fsync_dir(target);
    const auto failed = operation();
    CHECK(!failed && failed.error().code == errc_t::io_error);
    CHECK(fsync_dir_count(target) == count + 1);

    const auto before = sync_counts();
    auto       value  = operation().value();
    check_syncs(before, sync_counts(), retry_syncs);
    return value;
}

std::array<std::byte, 20>
raw_counter(const fs::path &root, deadline_t deadline)
{
    const auto  path = root / ".meta/token_seq";
    const fd_t  file(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat st {};
    CHECK(::fstat(file.fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 20);
    return file.receive<std::array<std::byte, 20>>(deadline);
}

write_ref_result_t
issue_token(object_store_t &store, const char *branch)
{
    auto result = create_ref(store, branch, sha256_t{1});
    CHECK(result.outcome == cas_outcome_t::ok && result.err == errc_t::ok);
    CHECK(result.attempted_head.tip_commit_id == sha256_t{1} && !result.version_token.empty());
    return result;
}

void
test_paused_link()
{
    const scratch_dir_t        dir("paused_link");
    const local_store_config_t cfg{dir.lineage_root(), dir.external_root(), true};
    CHECK(!fs::exists(cfg.lineage_root));
    pipe_t     paused, resume, result, issue;
    children_t children;
    const auto deadline = children.deadline;
    children.start([&] { // B: stage the initial counter, but lose the link to A.
        const auto          out  = result.take_writer();
        const auto          gate = issue.take_reader();
        const paused_hook_t hook(point_t::before_initial_link, paused, resume, deadline);
        const auto          store = local_store_t::open(cfg).value();
        CHECK(hook.status == 0);
        out.send(initial_link_eexist());
        out.send(sync_counts());
        gate.wait_release(deadline);
        out.send_token(issue_token(*store, "b").version_token);
    });
    paused.writer.close();
    resume.reader.close();
    result.writer.close();
    issue.reader.close();
    CHECK(paused.reader.receive<char>(deadline) == 'P');
    paused.reader.close();

    pipe_t first;
    children.start([&] { // A: install the counter and advance it before B resumes.
        resume.writer.close();
        result.reader.close();
        issue.writer.close();
        const auto out   = first.take_writer();
        const auto store = local_store_t::open(cfg).value();
        const auto a     = issue_token(*store, "a");
        out.send(a.attempted_head);
        out.send_token(a.version_token);
    });
    first.writer.close();
    const auto head_a  = first.reader.receive<ref_head_t>(deadline);
    const auto token_a = first.reader.receive_token(deadline);
    children.wait_last();
    const auto after_a = raw_counter(cfg.lineage_root, deadline);
    resume.writer.close();
    CHECK(result.reader.receive<std::uint64_t>(deadline) == 1);
    check_syncs({}, result.reader.receive<counts_t>(deadline), {meta, lineage_root, lineage_parent});
    // B has returned from open, but must not replace the counter until we inspect it.
    CHECK(raw_counter(cfg.lineage_root, deadline) == after_a);
    issue.writer.close();
    const auto token_b = result.reader.receive_token(deadline);
    children.wait_all();
    CHECK(!token_a.empty() && !token_b.empty() && token_a != token_b);
    const auto store = local_store_t::open({cfg.lineage_root, cfg.external_root, false}).value();
    const auto a     = read_ref(*store, "a").value();
    CHECK(a.head == head_a && a.version_token == token_a);
}

void
test_data_recheck()
{
    const scratch_dir_t        dir("data_recheck");
    const local_store_config_t cfg{dir.lineage_root(), dir.external_root(), true};
    CHECK(!fs::exists(cfg.lineage_root));
    pipe_t     paused, resume;
    children_t children;
    const auto deadline = children.deadline;
    children.start([&] {
        unsigned            probes         = 0;
        bool                attempted_link = false;
        const paused_hook_t hook(point_t::after_lineage_mkdir, paused, resume, deadline);
        set_hook(point_t::after_data_probe, [&]() noexcept { ++probes; });
        set_hook(point_t::before_initial_link, [&]() noexcept { attempted_link = true; });
        const auto before = initial_link_eexist();
        const auto store  = local_store_t::open(cfg);
        CHECK(hook.status == 0 && probes == 1);
        CHECK(initial_link_eexist() == before);
        CHECK(!attempted_link);
        CHECK(store);
    });
    paused.writer.close();
    resume.reader.close();
    CHECK(paused.reader.receive<char>(deadline) == 'P');
    paused.reader.close();
    children.start([&] {
        resume.writer.close();
        const auto store = local_store_t::open(cfg).value();
        CHECK(write_pack(*store, 12, std::array<std::byte, 4096>{}));
    });
    children.wait_last();
    CHECK(!fs::is_empty(cfg.lineage_root / "packs"));
    resume.writer.close();
    children.wait_all();
}

void
test_containment(bool symlink)
{
    const scratch_dir_t dir("containment");
    const auto          root    = dir.lineage_root();
    const auto          outer   = dir.external_root();
    const auto          inner   = outer / "nested";
    const auto          removed = root.parent_path() / "original";
    CHECK(fs::create_directory(inner));
    // For the real-directory swap, open binds inner before its parent is renamed.
    const local_store_config_t cfg{root, symlink ? outer : inner, true};
    int                        status = -1;
    reset();
    set_hook(point_t::after_lineage_mkdir, [&]() noexcept {
        status = run_test_main([&] {
            fs::rename(root, removed);
            if (symlink)
                fs::create_directory_symlink(inner, root);
            else
                fs::rename(outer, root);
        });
    });
    const auto opened = local_store_t::open(cfg);
    reset();
    CHECK(status == 0);
    CHECK(!opened && opened.error().code == (symlink ? errc_t::io_error : errc_t::invalid_argument));
    const auto swapped = symlink ? outer : root;
    CHECK(fs::is_empty(removed) && fs::is_empty(swapped / "nested"));
    CHECK(std::distance(fs::directory_iterator(swapped), fs::directory_iterator{}) == 1);
}

void
test_open_sync()
{
    const scratch_dir_t dir("open_sync");
    reset();
    CHECK(local_store_t::open({dir.lineage_root(), dir.external_root()}));
    const auto targets = {meta, lineage_root, lineage_parent};
    const auto before  = sync_counts();
    check_syncs({}, before, targets);
    const auto reopen = [&] { return local_store_t::open({dir.lineage_root(), dir.external_root(), false}); };
    CHECK(reopen());
    check_syncs(before, sync_counts(), targets);
    for (auto target : targets)
        CHECK(check_sync_recovery(target, targets, reopen));
}

void
test_read_sync()
{
    const scratch_dir_t dir("read_sync");
    const auto          store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    const auto          pack  = write_pack(*store, 12, std::array<std::byte, 4096>{}).value();
    node_t              leaf;
    leaf.slots[0]   = {slot_kind_t::page, pack.id, k_pack_header_bytes};
    const auto node = write_node(*store, leaf).value();
    commit_t   commit;
    commit.op_id        = {1};
    commit.branch       = "main";
    commit.eof          = 4096;
    commit.height       = 1;
    commit.root_node_id = node.id;
    const auto root     = write_commit(*store, commit).value();
    reset();
    const auto check_reads = [&](immutable_kind_t kind, const write_object_result_t &object,
                                 fsync_target_t target) {
        const auto get    = [&] { return store->get_immutable(kind, object.id_hex, object.receipt.size); };
        const auto stat   = [&] { return store->stat_immutable(kind, object.id_hex); };
        auto       before = sync_counts();
        const auto bytes  = get().value();
        CHECK(bytes.size() == object.receipt.size && sha256(bytes).value() == object.id);
        check_syncs(before, sync_counts(), {target});
        before = sync_counts();
        std::array<std::byte, 8> header{};
        CHECK(store->get_immutable_range(kind, object.id_hex, 0, header));
        CHECK(std::ranges::equal(header, std::span(bytes).first(header.size())));
        check_syncs(before, sync_counts(), {target});
        before = sync_counts();
        CHECK(stat().value().size == bytes.size());
        check_syncs(before, sync_counts(), {target});
        CHECK(check_sync_recovery(target, {target}, get) == bytes);
        CHECK(check_sync_recovery(target, {target}, stat).size == bytes.size());
        return header;
    };
    const auto expected = check_reads(immutable_kind_t::pack, pack, packs);
    check_reads(immutable_kind_t::node, node, nodes);
    check_reads(immutable_kind_t::commit, root, commits);

    std::array<std::byte, 8> out;
    out.fill(std::byte{0xa5});
    const auto sentinel = out;
    const auto read = [&] { return store->get_immutable_range(immutable_kind_t::pack, pack.id_hex, 0, out); };
    const auto before = sync_counts();
    fail_next_fsync_dir(packs);
    const auto failed = read();
    CHECK(!failed && failed.error().code == errc_t::io_error && out == sentinel);
    check_syncs(before, sync_counts(), {packs});
    CHECK(read() && out == expected);
    check_syncs(before, sync_counts(), {packs, packs});
}

} // namespace

int
main()
{
    return run_test_main([] {
        test_paused_link();
        test_data_recheck();
        test_containment(true);
        test_containment(false);
        test_open_sync();
        test_read_sync();
    });
}
