#include <algorithm>
#include <span>
#include <string_view>
#include <vector>

#include "native.hpp"
#include "replay.hpp"
#include "store_test_common.hpp"
#include "test_binding.hpp"

namespace {
using namespace objstore;
using nt::bytes_t;
constexpr size_t page = 4096, length = 256 * page;

struct piece_t {
    size_t     end;
    H5FD_mem_t type;
};

// RFC 12: change just the type for identical calls, then change the cuts too.
// The middle piece crosses a page boundary with both ends unaligned.
constexpr piece_t raw[]      = {{length, H5FD_MEM_DRAW}};
constexpr piece_t metadata[] = {{length, H5FD_MEM_OHDR}};
constexpr piece_t mixed[]    = {{page - 3, H5FD_MEM_DRAW},
                                {page + 17, H5FD_MEM_BTREE},
                                {length - 7, H5FD_MEM_DEFAULT},
                                {length, H5FD_MEM_OHDR}};
constexpr piece_t swapped[]  = {{page - 3, H5FD_MEM_OHDR},
                                {page + 17, H5FD_MEM_DRAW},
                                {length - 7, H5FD_MEM_BTREE},
                                {length, H5FD_MEM_DEFAULT}};

publish_result_t
write_native(os_store_t &store, const char *branch, const engine_config_t &config,
             std::span<const piece_t> pieces, const bytes_t &image)
{
    os_txn_t *t{};
    const int map = config.map_policy == map_policy_t::fixed ? OS_MAP_FIXED : OS_MAP_HYBRID;
    CHECK(os_begin_with_map(&store, OS_UPDATE, branch, nullptr, "bytes", 0, map, &t) == OS_OK);
    const auto [cls, file] = nt::callbacks(t);
    CHECK(cls && file && cls->set_eoa(file, H5FD_MEM_DEFAULT, image.size()) == 0);
    auto  &log   = nt::trace();
    size_t start = 0;
    log.enabled  = true;
    for (auto [end, type] : pieces) {
        CHECK(start < end && end <= image.size());
        const auto before = log.events.size();
        CHECK(cls->write(file, type, H5P_DEFAULT, start, end - start, image.data() + start) == 0);
        CHECK(!log.lost && log.events.size() == before + 1);
        const auto &e = log.events.back();
        CHECK(e.serial == t->info.serial && e.op == "write" && !e.discarded && e.result == 0);
        CHECK(e.type == type && e.address == start && e.length == end - start);
        start = end;
    }
    log.enabled = false;
    CHECK(start == image.size() && cls->close(file) == 0);
    const auto result = nt::publish_synthetic(t);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    return result;
}

// One pack, one node. Build their canonical identities without any callback
// data, then allow only the actual publication identity in the commit body.
node_t
expected_node(const bytes_t &image, map_policy_t policy)
{
    const auto encoded = encode_pack(12, image).value();
    const auto pack    = sha256(encoded).value();
    node_t     node;
    if (policy == map_policy_t::hybrid) {
        node.level    = 1;
        node.slots[0] = {slot_kind_t::native_extent, pack, k_pack_header_bytes};
    }
    else {
        node.packs.push_back(leaf_pack_from_encoded(pack, encoded).value().value());
        for (size_t i = 0; i < node.slots.size(); ++i)
            node.slots[i] = {slot_kind_t::page, pack, k_pack_header_bytes + i * page};
    }
    return node;
}

void
check_pin(object_store_t &store, const sha256_t &pin, const bytes_t &expected)
{
    auto reader = session_t::open_commit(store, pin, {}).value();
    CHECK(reader->pinned_commit() == pin && reader->eof() == expected.size());
    CHECK(reader->set_eoa(expected.size()));
    // No H5FD_mem_t reaches the engine. Read out of order and across both
    // page and callback boundaries before requesting the complete image.
    auto check = [&](size_t start, size_t count) {
        bytes_t got(count, std::byte{0xa5});
        CHECK(reader->read(start, got));
        CHECK(std::ranges::equal(got, std::span(expected).subspan(start, count)));
    };
    if (!expected.empty()) {
        check(length - 1, 1);
        check(137 * page, 3 * page);
        check(page - 5, 27);
        check(0, page);
        check(17, 2 * page + 3);
        check(length - page, page - 1);
        check(length - 13, 13);
    }
    check(0, expected.size());
    CHECK(replay::exported(store, pin) == expected);
}

void
run(map_policy_t policy)
{
    bytes_t image(length);
    for (size_t i = 0; i < length; ++i)
        image[i] = std::byte((i / page + 17 * i + i % 251) & 255);

    const engine_config_t        config{.map_policy = policy};
    const auto                   node       = expected_node(image, policy);
    const auto                   node_bytes = encode_node(node).value();
    const auto                   root       = sha256(node_bytes).value();
    objstore_test::scratch_dir_t dir("mixed_types");
    const local_store_config_t   paths{dir.lineage_root(), dir.external_root()};
    os_store_t                   store;
    store.backend = local_store_t::open(paths).value();
    store.journal = objstore_test::native_journal(dir.lineage_root().parent_path());
    genesis_spec_t spec;
    spec.branch        = "main";
    const auto genesis = create_genesis(*store.backend, *store.journal, spec);
    CHECK(genesis.status == publish_status_t::published);

    // Start each writer from the empty pin, never from an already correct image.
    struct variant_t {
        const char              *branch;
        std::span<const piece_t> pieces;
    };
    constexpr variant_t variants[] = {{"a", raw}, {"b", metadata}, {"c", mixed}, {"d", swapped}, {"e", {}}};
    struct publication_t {
        sha256_t pin;
        bytes_t  commit_bytes;
    };
    std::vector<publication_t> publications;
    for (auto [branch, pieces] : variants) {
        std::printf("branch=%s native writes=%zu\n", branch, pieces.size());
        CHECK(fork_branch(*store.backend, *store.journal, genesis.commit_id, branch).status ==
              publish_status_t::published);
        publish_result_t result;
        if (pieces.empty()) {
            // No hint at all: H5FD_MEM_DEFAULT would still be a typed callback.
            auto writer =
                session_t::open_branch_write(*store.backend, *store.journal, branch, config).value();
            CHECK(writer->set_eoa(length) && writer->write(0, image));
            result = writer->publish();
        }
        else
            result = write_native(store, branch, config, pieces, image);
        CHECK(result.status == publish_status_t::published);
        CHECK(read_ref(*store.backend, branch).value().head.tip_commit_id == result.commit_id);
        commit_t expected;
        expected.parent_id    = genesis.commit_id;
        expected.branch       = branch;
        expected.op_id        = result.op;
        expected.eof          = length;
        expected.height       = node.level + 1;
        expected.root_node_id = root;
        // The parent is shared. Only the requested branch and the independently
        // minted operation ID may vary (and hence the checksum and commit ID).
        publications.push_back({result.commit_id, encode_commit(expected).value()});
        CHECK(sha256(publications.back().commit_bytes).value() == result.commit_id);
    }

    CHECK(!store.users);
    store.backend.reset();
    auto reopened = local_store_t::open({paths.lineage_root, paths.external_root, false}).value();
    check_pin(*reopened, genesis.commit_id, {});
    for (const auto &[pin, commit_bytes] : publications) {
        const auto id = format_hex64(pin);
        std::printf("pin=%s\n", id.c_str());
        CHECK(reopened->get_immutable(immutable_kind_t::commit, id, k_max_commit_bytes).value() ==
              commit_bytes);
        const auto c = read_commit(*reopened, id).value();
        CHECK(c.root_node_id == root && c.height == node.level + 1);
        CHECK(reopened->get_immutable(immutable_kind_t::node, format_hex64(c.root_node_id), k_max_node_bytes)
                  .value() == node_bytes);
        const auto stored =
            read_node_with_extents(*reopened, format_hex64(c.root_node_id), c.page_log2).value();
        CHECK(stored.level == node.level && stored.slots[0].kind == node.slots[0].kind);
        check_pin(*reopened, pin, image);
    }
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 2);
        const std::string_view policy(argv[1]);
        CHECK(policy == "fixed" || policy == "hybrid");
        run(policy == "fixed" ? map_policy_t::fixed : map_policy_t::hybrid);
    });
}
