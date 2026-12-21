#include "test_journal.hpp"
#include "engine_fixture.hpp"
#include "store_test_process.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

void
check_export(object_store_t &store, const sha256_t &id, const std::vector<std::byte> &expected,
             const char *hash)
{
    std::vector<std::byte> actual;
    CHECK(export_bytes(store, id, actual));
    CHECK(actual == expected && sha256_hex(actual).value() == hash);
}

node_t
check_leaf(object_store_t &store, const commit_t &commit, std::size_t pages)
{
    CHECK(commit.branch == "main" && commit.page_log2 == 12 && commit.height == 1);
    CHECK(commit.eof == 16384 && commit.base_limit == 5000 && commit.base && commit.base->size == 16384);
    const auto leaf = read_node(store, format_hex64(commit.root_node_id)).value();
    CHECK(leaf.level == 0);
    for (std::size_t i = 0; i < leaf.slots.size(); ++i) {
        const auto &slot = leaf.slots[i];
        CHECK(slot.kind == (i < pages ? slot_kind_t::page : slot_kind_t::empty));
        if (i < pages)
            CHECK(slot.byte_offset == (i == 2 ? 4160 : 64));
    }
    return leaf;
}

void
advance(object_store_t &store, const sha256_t &c1)
{
    objstore_test::test_journal_t owner;
    const auto                    expected = reference_snapshots();
    check_reader(*session_t::open_branch_read(store, "main", {}).value(), c1, expected[0]);
    check_export(store, c1, expected[0], k_c1);
    observed_store_t calls(store);
    auto             writer = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    CHECK(writer->pinned_commit() == c1);
    const auto c2 = write_c2(*writer);
    CHECK(calls.packs == 1 && calls.nodes == 1 && calls.commits == 1 && calls.refs == 1);
    CHECK(read_ref(store, "main").value().head.tip_commit_id == c2);
    CHECK(read_commit(store, format_hex64(c2)).value().parent_id == c1);
}

// Only these content IDs should repeat. Commit IDs and ref tokens are not deterministic.
struct layout_t {
    sha256_t root1, root2, pack_a, pack_b, pack_c;
    bool     operator==(const layout_t &) const = default;
};

layout_t
layout(object_store_t &store, const sha256_t &genesis, const sha256_t &c1, const sha256_t &c2)
{
    const auto first  = read_commit(store, format_hex64(c1)).value();
    const auto second = read_commit(store, format_hex64(c2)).value();
    CHECK(first.parent_id == genesis && second.parent_id == c1);
    const auto one = check_leaf(store, first, 3);
    const auto two = check_leaf(store, second, 2);
    const auto a = one.slots[0].object_id, b = one.slots[1].object_id, c = two.slots[1].object_id;
    CHECK(a != b && b == one.slots[2].object_id);
    CHECK(two.slots[0].object_id == a && c != a && c != b);
    for (const auto &id : {a, b, c}) {
        const auto pack = read_pack(store, format_hex64(id)).value();
        CHECK(pack.header.page_log2 == 12 && pack.header.page_count == (id == c ? 1u : 2u));
        CHECK(store.stat_immutable(immutable_kind_t::pack, format_hex64(id)).value().size ==
              (id == c ? 4164u : 8264u));
    }
    return {first.root_node_id, second.root_node_id, a, b, c};
}

void
child(char *exe, std::string_view phase, object_store_t &store, const sha256_t &expected_tip)
{
    CHECK(read_ref(store, "main").value().head.tip_commit_id == expected_tip);
    if (phase == "--write" || phase == "--stage") {
        write_c1(store, expected_tip, phase == "--stage" ? exe : nullptr);
        CHECK(phase == "--write"); // Staging must replace this process image, never return.
    }
    else if (phase == "--genesis") {
        const auto commit = read_commit(store, format_hex64(expected_tip)).value();
        CHECK(!commit.parent_id && commit.height == 0 && is_all_zero(commit.root_node_id));
        check_reader(*session_t::open_branch_read(store, "main", {}).value(), expected_tip, t1_base(), 16384);
        check_export(store, expected_tip, t1_base(), k_base_hash);
    }
    else if (phase == "--advance")
        advance(store, expected_tip);
    else {
        CHECK(phase == "--verify");
        const auto expected = reference_snapshots();
        const auto c2       = read_commit(store, format_hex64(expected_tip)).value();
        CHECK(c2.parent_id);
        check_reader(*session_t::open_branch_read(store, "main", {}).value(), expected_tip, expected[1]);
        check_export(store, expected_tip, expected[1], k_c2);
        check_export(store, *c2.parent_id, expected[0], k_c1);
    }
}

struct restart_t {
    scratch_dir_t dir{"engine_restart"};
    char         *exe;
    sha256_t      genesis;

    explicit restart_t(char *program) : exe(program)
    {
        auto store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
        genesis    = init_trace(*store, dir.external_root(), t1_trace(false));
        check_export(*store, genesis, t1_base(), k_base_hash);
    }

    auto
    open() const
    {
        return local_store_t::open({dir.lineage_root(), dir.external_root(), false}).value();
    }

    // No store object crosses a fork. Each phase starts with a new executable image.
    void
    run(std::string phase, const sha256_t &expected_tip) const
    {
        auto       lineage = dir.lineage_root().string(), external = dir.external_root().string();
        auto       tip = format_hex64(expected_tip);
        char      *args[]{exe, phase.data(), lineage.data(), external.data(), tip.data(), nullptr};
        children_t children;
        children.start([&] {
            ::execv(exe, args);
            throw std::system_error(errno, std::generic_category(), "execv");
        });
        children.wait_last();
    }

    layout_t
    published() const
    {
        run("--write", genesis);
        const auto c1 = read_ref(*open(), "main").value().head.tip_commit_id;
        run("--advance", c1);
        const auto c2 = read_ref(*open(), "main").value().head.tip_commit_id;
        run("--verify", c2);
        return layout(*open(), genesis, c1, c2);
    }
};

} // namespace

int
main(int argc, char **argv)
{
    return run_test_main([&] {
        if (argc == 1) {
            const auto first = restart_t(argv[0]).published();
            CHECK(restart_t(argv[0]).published() == first);
            const restart_t staged(argv[0]);
            const auto      prior = read_ref(*staged.open(), "main").value();
            staged.run("--stage", staged.genesis);
            staged.run("--genesis", staged.genesis);
            const auto reopened = staged.open();
            check_ref(*reopened, "main", prior);
            // An unchanged branch alone would also pass if the child skipped both flushes.
            CHECK(read_pack(*reopened, format_hex64(first.pack_a)));
            CHECK(read_pack(*reopened, format_hex64(first.pack_b)));
            return;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--discard")
            return;
        CHECK(argc == 5);
        auto store = local_store_t::open({argv[2], argv[3], false}).value();
        child(argv[0], argv[1], *store, parse_hex64(argv[4]).value());
    });
}
