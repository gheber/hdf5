#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <vector>

#include "counted_store.hpp"
#include "engine_fixture.hpp"
#include "../../src/engine/radix.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {
using bytes_t              = std::vector<std::byte>;
constexpr std::size_t page = 4096;

void
put(bytes_t &wire, std::size_t offset, std::uint32_t value, unsigned width = 4)
{
    for (unsigned i = 0; i < width; ++i)
        wire.at(offset + i) = static_cast<std::byte>(value >> (8 * i));
}

struct fixture_t : base_fixture_t {
    bytes_t               payload = bytes_t(3 * page, std::byte{17});
    write_object_result_t pack;
    bytes_t               wire;

    fixture_t()
    {
        payload[page]      = std::byte{42};
        payload[2 * page]  = std::byte{43};
        pack               = write_pack(*store, 12, payload).value();
        const auto encoded = encode_pack(12, payload).value();
        node_t     leaf;
        leaf.slots[0] = {slot_kind_t::page, pack.id, 64 + page};
        leaf.slots[1] = {slot_kind_t::page, pack.id, 64 + 2 * page};
        wire          = encode_node(leaf).value();
        wire.resize(32);
        wire[0] = std::byte{'X'};
        wire.resize(104);
        put(wire, 32, 1);
        std::memcpy(wire.data() + 36, pack.id.data(), 32);
        put(wire, 68, page);
        put(wire, 72, 3);
        std::ranges::copy(std::span(encoded).last(12), wire.begin() + 76);
        put(wire, 92, 1);
        put(wire, 96, 1, 2);
        put(wire, 100, 2);
    }

    sha256_t
    save_node(const bytes_t &data)
    {
        auto id = sha256(data).value();
        CHECK(store->put_immutable(immutable_kind_t::node, format_hex64(id), data));
        return id;
    }
    sha256_t
    pin()
    {
        commit_t c;
        c.branch       = "main";
        c.op_id        = mint_id128().value();
        c.root_node_id = save_node(wire);
        c.height       = 1;
        c.eof          = 2 * page;
        return write_commit(*store, c).value().id;
    }
};

struct traffic_t : counted_store_t {
    using counted_store_t::counted_store_t;
    unsigned gets = 0, nodes_read = 0;
    bool     damage = false, damage_node = false;
    result_t<bytes_t>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        auto data = counted_store_t::get_immutable(kind, id, limit);
        if (kind == immutable_kind_t::node) {
            ++nodes_read;
            if (damage_node && data)
                data->at(76) ^= std::byte{1};
        }
        return data;
    }
    result_t<void>
    get_checked_pack_range(std::string_view id, std::uint64_t total, std::uint64_t offset,
                           std::span<std::byte> out) override
    {
        CHECK(total == 64 + 3 * (page + 4));
        CHECK(offset >= 64 + page && offset + out.size() <= 64 + 3 * page);
        ++gets;
        auto read = counted_store_t::get_immutable_range(immutable_kind_t::pack, id, offset, out);
        if (read && damage)
            out.back() ^= std::byte{1};
        return read;
    }
};

void
codec()
{
    fixture_t f;
    auto      decoded = decode_node_with_extents(f.wire, 12).value();
    CHECK(decoded.slots[1].byte_offset == 64 + 2 * page && decoded.slots[1].object_id == f.pack.id);
    CHECK(!decode_node_with_extents(f.wire, 13));
    CHECK(encode_node(decoded).value() == f.wire);
    auto incomplete = decoded;
    incomplete.packs.front().crcs.pop_back();
    CHECK(!encode_node(incomplete));
    incomplete          = decoded;
    incomplete.slots[2] = {slot_kind_t::page, {7}, 64};
    CHECK(!encode_node(incomplete));
    incomplete.slots[2] = {slot_kind_t::external_page, {7}, 64};
    CHECK(!encode_node(incomplete));
    CHECK(valid_node_size(f.wire.size()));
    for (std::size_t n = 0; n < f.wire.size(); ++n)
        CHECK(!decode_node(std::span(f.wire).first(n)));
    for (auto [offset, value] : std::vector<std::pair<unsigned, unsigned>>{{32, 0},
                                                                           {32, UINT32_MAX},
                                                                           {68, 33},
                                                                           {68, 0},
                                                                           {72, UINT32_MAX},
                                                                           {72, 0},
                                                                           {88, 256},
                                                                           {88, 1},
                                                                           {88, 65536},
                                                                           {92, 3},
                                                                           {96, 0},
                                                                           {96, 2}}) {
        auto bad = f.wire;
        put(bad, offset, value);
        CHECK(!decode_node(bad));
    }
    auto bad = f.wire;
    std::fill_n(bad.begin() + 36, 32, std::byte{});
    CHECK(!decode_node(bad));
    bad = f.wire;
    bad.push_back(std::byte{});
    CHECK(!decode_node(bad));
    bad.resize(k_max_node_bytes + 1);
    CHECK(!decode_node(bad));

    auto two = f.wire;
    two.insert(two.begin() + 88, f.wire.begin() + 36, f.wire.begin() + 88);
    put(two, 32, 2);
    put(two, 150, 1, 2);
    CHECK(!decode_node(two)); // Duplicate ID.
    two[88] ^= std::byte{1};
    CHECK(decode_node(two));
    put(two, 150, 0, 2);
    CHECK(!decode_node(two)); // Unused dictionary entry.
    put(two, 142, 1, 2);
    CHECK(!decode_node(two)); // Out of first-use order.

    node_t full;
    full.slots.fill(decoded.slots[0]);
    auto dense = encode_node(full).value();
    std::copy_n(dense.begin() + 1, 31, f.wire.begin() + 1);
    CHECK(decode_node(f.wire)); // Partially occupied legacy dense leaf.
    f.wire.resize(88 + 256 * 8);
    for (unsigned i = 0; i < 256; ++i)
        put(f.wire, 88 + 8 * i, i);
    const auto dense_leaf = decode_node(f.wire).value();
    CHECK(dense_leaf.slots.back().object_id == f.pack.id);
    CHECK(encode_node(dense_leaf).value() == f.wire);
}

void
reads()
{
    fixture_t       f;
    auto            pin = f.pin();
    traffic_t       calls(*f.store);
    node_cache_t    shared(calls, 1);
    engine_config_t cfg;
    cfg.page_cache_max    = 1;
    cfg.shared_node_cache = &shared;
    calls.damage_node     = true;
    auto reader           = session_t::open_commit(calls, pin, cfg).value();
    CHECK(reader->set_eoa(2 * page));
    bytes_t out(2 * page, std::byte{77});
    check_error(reader->read(0, out), errc_t::corrupt);
    CHECK(calls.gets == 0);
    calls.damage_node = false;
    check_bytes(*reader, 0, std::span(f.payload).subspan(page));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 1));
    CHECK(calls.gets == 2 && calls.nodes_read == 2);
    cfg.node_cache_max = cfg.page_cache_max = 0;
    auto other                              = session_t::open_commit(calls, pin, cfg).value();
    CHECK(other->set_eoa(2 * page));
    check_bytes(*other, page, std::span(f.payload).subspan(2 * page, 1));
    CHECK(calls.nodes_read == 2 && calls.gets == 3 && calls.pack_stats == 3);
    calls.damage = true;
    check_error(other->read(0, out), errc_t::corrupt);
    CHECK(out == bytes_t(2 * page, std::byte{77}));
    calls.damage = false;
    auto path    = f.dir.lineage_root() / "packs" / f.pack.id_hex;
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) + 1);
    check_error(other->read(0, out), errc_t::corrupt);
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) - 1);
    check_error(other->read(0, out), errc_t::short_object);
}

void
scoped_reads()
{
    fixture_t f;
    auto leaf = [&](unsigned ordinal) {
        bytes_t data(80);
        std::memcpy(data.data(), "H5OSSCP1", 8);
        put(data, 8, 1, 2);
        put(data, 10, 12, 1);
        put(data, 12, 1, 2);
        put(data, 28, crc32c(std::span(data).first(28)));
        put(data, 36, 3);
        put(data, 40, ordinal);
        put(data, 44, crc32c(std::span(f.payload).subspan(ordinal * page, page)));
        std::memcpy(data.data() + 48, f.pack.id.data(), 32);
        return data;
    };
    auto pin_root = [&](const sha256_t &root, std::uint8_t height) {
        commit_t c;
        c.branch       = "main";
        c.op_id        = mint_id128().value();
        c.height       = height;
        c.eof          = height == 1 ? page : 256 * page + 1;
        c.root_node_id = root;
        auto wire = encode_commit(c).value();
        put(wire, 8, 3, 2);
        put(wire, 172, crc32c(std::span(wire).first(172)));
        put(wire, wire.size() - 4, crc32c(std::span(wire).first(wire.size() - 4)));
        const auto id = sha256(wire).value();
        CHECK(f.store->put_immutable(immutable_kind_t::commit, format_hex64(id), wire));
        return id;
    };
    auto pin = [&](const bytes_t &second) {
        node_t root;
        root.level    = 1;
        root.slots[0] = {slot_kind_t::child, f.save_node(leaf(1)), 0};
        root.slots[1] = {slot_kind_t::child, f.save_node(second), 0};
        return pin_root(write_node(*f.store, root).value().id, 2);
    };
    const auto good = pin(leaf(2));
    traffic_t  calls(*f.store);
    auto open = [&](sha256_t id, unsigned capacity, unsigned nodes = 2) {
        engine_config_t cfg;
        cfg.page_cache_max = capacity;
        cfg.node_cache_max = nodes;
        auto reader = session_t::open_commit(calls, id, cfg).value();
        CHECK(reader->set_eoa(257 * page));
        return reader;
    };
    bytes_t out(2, std::byte{77});
    // The generic codec permits a zero-population bitmap, but a committed root cannot be empty.
    node_t empty;
    empty.level = 1;
    auto empty_reader = open(pin_root(write_node(*f.store, empty).value().id, 2), 1);
    check_error(empty_reader->read(0, out), errc_t::corrupt);
    CHECK(out == bytes_t(2, std::byte{77}) && calls.gets == 0);

    // Keep the original ID so a digest-first reader would misclassify both truncations.
    const auto victim = f.save_node(leaf(0));
    const auto path_to_leaf = f.dir.lineage_root() / "nodes" / format_hex64(victim);
    auto truncated = open(pin_root(victim, 1), 1);
    std::filesystem::resize_file(path_to_leaf, leaf(0).size() - 1);
    check_error(truncated->read(0, out), errc_t::short_object);
    std::filesystem::resize_file(path_to_leaf, k_node_header_bytes - 1);
    check_error(truncated->read(0, out), errc_t::short_object);
    CHECK(out == bytes_t(2, std::byte{77}) && calls.gets == 0);

    auto reader = open(good, 1);
    calls.damage_node = true;
    check_error(reader->read(0, out), errc_t::corrupt);
    CHECK(calls.gets == 0);
    calls.damage_node = false;
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 2));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 2));
    CHECK(calls.gets == 1);
    check_bytes(*reader, page, bytes_t(2));
    calls.damage = true; // Last physical byte, outside the logical EOF.
    check_error(reader->read(256 * page, out), errc_t::corrupt);
    CHECK(out == bytes_t(2, std::byte{77}));
    calls.damage = false;
    check_bytes(*reader, 256 * page, bytes_t{std::byte{43}, std::byte{}});
    // At one node only the leaf survives. At zero, even a warm page needs both nodes again.
    for (unsigned nodes : {0, 1, 2}) {
        auto limited = open(good, 1, nodes);
        const auto before = calls.nodes_read;
        check_bytes(*limited, 0, std::span(f.payload).subspan(page, 1));
        CHECK(calls.nodes_read == before + 2);
        check_bytes(*limited, 0, std::span(f.payload).subspan(page, 1));
        CHECK(calls.nodes_read == before + (nodes == 0 ? 4 : 2));
        const auto warm = calls.nodes_read;
        check_bytes(*limited, 256 * page, std::span(f.payload).subspan(2 * page, 1));
        CHECK(calls.nodes_read == warm + (nodes == 2 ? 1 : 2));
    }
    for (unsigned field : {32, 36, 40, 44}) {
        auto bad = leaf(1);
        if (field == 36)
            put(bad, field, 4); // Valid geometry, inconsistent with the earlier leaf.
        else
            bad[field] ^= std::byte{2};
        auto conflict = open(pin(bad), 1, 0); // Claims must survive without any cached nodes.
        check_bytes(*conflict, 0, std::span(f.payload).subspan(page, 1));
        const auto before = calls.pack_stats;
        check_error(conflict->read(256 * page, out), errc_t::corrupt);
        CHECK(calls.pack_stats == before);
    }
    // The physical checksum table would not fit even in an otherwise empty node.
    bytes_t large(4096 * page);
    large[4095 * page] = std::byte{123};
    const auto pack = write_pack(*f.store, 12, large).value();
    auto one = leaf(1);
    put(one, 36, 4096);
    put(one, 40, 4095);
    put(one, 44, crc32c(std::span(large).last(page)));
    std::memcpy(one.data() + 48, pack.id.data(), 32);
    auto single = session_t::open_commit(*f.store, pin_root(f.save_node(one), 1), {.page_cache_max = 0}).value();
    CHECK(single->set_eoa(page));
    check_bytes(*single, 0, std::span(large).last(page));
    for (std::size_t n = 0; n < one.size(); ++n)
        CHECK(!decode_scoped_leaf(std::span(one).first(n)));
    one.push_back(std::byte{});
    CHECK(!decode_scoped_leaf(one));
    check_error(open(pin(f.wire), 0)->read(256 * page, out), errc_t::corrupt);
    auto prior = read_ref(*f.store, "main").value();
    CHECK(advance_ref(*f.store, "main", prior, good).outcome == cas_outcome_t::ok);
    test_journal_t owner;
    check_error(session_t::open_branch_write(*f.store, *owner.journal, "main", {}), errc_t::unsupported,
                reason_t::read_only);
    CHECK(!encode_commit(read_commit(*f.store, format_hex64(good)).value()));
    const auto path = f.dir.lineage_root() / "packs" / f.pack.id_hex;
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) - 1);
    check_error(reader->read(256 * page, out), errc_t::short_object);
}

void
conflicting_tables()
{
    fixture_t f;
    node_t    root;
    root.level    = 1;
    root.slots[0] = {slot_kind_t::child, f.save_node(f.wire), 0};
    f.wire[76] ^= std::byte{1}; // Even a CRC for an unmapped ordinal must agree.
    root.slots[1] = {slot_kind_t::child, f.save_node(f.wire), 0};
    commit_t c;
    c.branch       = "main";
    c.op_id        = mint_id128().value();
    c.root_node_id = write_node(*f.store, root).value().id;
    c.height       = 2;
    c.eof          = 258 * page;
    const auto pin = write_commit(*f.store, c).value().id;
    traffic_t  calls(*f.store);
    auto       reader = session_t::open_commit(calls, pin, {.node_cache_max = 0}).value();
    CHECK(reader->set_eoa(c.eof));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 1));
    bytes_t out(1);
    check_error(reader->read(256 * page, out), errc_t::corrupt);
    CHECK(calls.gets == 1);
}

void
import_layout()
{
    base_fixture_t f;
    test_journal_t owner;
    genesis_spec_t spec;
    spec.branch    = "image";
    spec.page_log2 = 16;
    CHECK(create_genesis(*f.store, *owner.journal, spec).status == publish_status_t::published);
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, spec.branch, {}).value();
    // Same geometry and flush boundaries as h5objstore import.
    bytes_t chunk(8 << 20, std::byte{11});
    CHECK(writer->set_eoa(2 * chunk.size()));
    CHECK(writer->write(0, chunk) && writer->flush());
    chunk.front() = std::byte{22};
    CHECK(writer->write(chunk.size(), chunk) && writer->flush());
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    const auto head = read_commit(*f.store, format_hex64(result.commit_id)).value();
    CHECK(head.height == 1);
    const auto leaf = read_node_with_extents(*f.store, format_hex64(head.root_node_id), 16).value();
    CHECK(leaf.packs.size() == 2 && leaf.packs[0].id != leaf.packs[1].id);
    for (const auto &pack : leaf.packs) {
        const auto encoded =
            f.store->get_immutable(immutable_kind_t::pack, format_hex64(pack.id), k_default_pack_target)
                .value();
        CHECK(pack.header.page_count == 128);
        CHECK(std::ranges::equal(pack.crcs, std::span(encoded).last(512)));
    }
    CHECK(leaf.slots[128].object_id == leaf.packs[1].id && leaf.slots[128].byte_offset == 64);
}

void
size_limit()
{
    constexpr auto pages   = (k_max_node_bytes - k_node_header_bytes - 4 - 40 - 8) / 4;
    const auto     encoded = encode_pack(5, bytes_t(pages * 32)).value();
    const auto     id      = sha256(encoded).value();
    node_t         leaf;
    leaf.packs.push_back(leaf_pack_from_encoded(id, encoded).value().value());
    leaf.slots[0]    = {slot_kind_t::page, id, 64};
    const auto exact = encode_node(leaf).value();
    CHECK(exact.size() == k_max_node_bytes && decode_node(exact).value().packs.size() == 1);
    leaf.slots[1] = leaf.slots[0];
    CHECK(!encode_node(leaf));
    const auto large = encode_pack(5, bytes_t((pages + 1) * 32)).value();
    CHECK(!leaf_pack_from_encoded(sha256(large).value(), large).value());
}

void
same_id_overwrite()
{
    fixture_t          f;
    const auto         g = page_geometry_t::make(12).value();
    radix_t            tree(*f.store, g, 0);
    const radix_root_t root{f.save_node(f.wire), 1};
    auto               leaf = decode_node(f.wire).value();
    auto              &pack = leaf.packs.front();
    const std::array   edits{radix_edit_t{0, leaf.slots[0], &pack}};
    CHECK(tree.rebuild(root, g.page_limit(), edits).value() == root);

    pack.crcs.front() ^= std::byte{1}; // Unmapped ordinal, unchanged page mapping.
    pack.table_digest = sha256(pack.crcs).value();
    check_error(tree.rebuild(root, g.page_limit(), edits), errc_t::corrupt);
}

void
downgrade()
{
    base_fixture_t f;
    const auto     g = page_geometry_t::make(5).value();
    radix_t        tree(*f.store, g, 0);
    auto           make_pack = [&](unsigned count) {
        const bytes_t payload(count * 32, std::byte{11});
        const auto    id = write_pack(*f.store, 5, payload).value().id;
        return leaf_pack_from_encoded(id, encode_pack(5, payload).value()).value().value();
    };
    const auto original = make_pack(32);
    for (unsigned count : {3020u, 3050u}) { // Overflow with overhead only, then CRC bytes alone.
        const auto       staged = make_pack(count);
        const std::array edits{radix_edit_t{1, {slot_kind_t::page, staged.id, 64}, &staged}};
        auto             rebuild = [&](leaf_pack_t pack) {
            node_t leaf;
            leaf.slots[0] = {slot_kind_t::page, pack.id, 64};
            leaf.packs.push_back(pack);
            const auto root = write_node(*f.store, leaf).value().id;
            return tree.rebuild({root, 1}, g.page_limit(), edits);
        };
        const auto root = rebuild(original).value();
        const auto leaf = read_node_with_extents(*f.store, format_hex64(root.root_node_id), 5).value();
        CHECK(leaf.packs.empty() && leaf.slots[0].object_id == original.id &&
              leaf.slots[1].object_id == staged.id);
        auto bad = original;
        bad.crcs.back() ^= std::byte{1}; // Valid node digest, conflicting unmapped ordinal.
        bad.table_digest = sha256(bad.crcs).value();
        check_error(rebuild(bad), errc_t::corrupt);
        bad = original;
        --bad.header.page_count;
        bad.crcs.resize(4 * bad.header.page_count);
        bad.table_digest = sha256(bad.crcs).value();
        check_error(rebuild(bad), errc_t::corrupt);
    }
}

void
rewrite()
{
    fixture_t  f;
    const auto pin   = f.pin();
    const auto prior = read_ref(*f.store, "main").value();
    CHECK(advance_ref(*f.store, "main", prior, pin).outcome == cas_outcome_t::ok);
    test_journal_t owner;
    auto           writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(2 * page));
    f.payload[page + 1] = std::byte{99};
    CHECK(writer->write(1, std::span(f.payload).subspan(page + 1, 1)));
    auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    const auto head = read_commit(*f.store, format_hex64(result.commit_id)).value();
    auto       bytes =
        f.store->get_immutable(immutable_kind_t::node, format_hex64(head.root_node_id), k_max_node_bytes)
            .value();
    CHECK(bytes[0] == std::byte{'X'});
    const auto leaf = decode_node_with_extents(bytes, 12).value();
    CHECK(leaf.packs.size() == 2);
    CHECK(leaf.packs[0].id == leaf.slots[0].object_id);
    CHECK(leaf.packs[1].id == f.pack.id && leaf.slots[1].byte_offset == 64 + 2 * page);
    CHECK(leaf.packs[1].crcs == decode_node(f.wire).value().packs.front().crcs);
    CHECK(encode_node(leaf).value() == bytes);
    auto reader = session_t::open_commit(*f.store, result.commit_id, {}).value();
    CHECK(reader->set_eoa(2 * page));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page));
}
} // namespace

int
main()
{
    return run_test_main([] {
        codec();
        reads();
        scoped_reads();
        conflicting_tables();
        size_limit();
        import_layout();
        same_id_overwrite();
        downgrade();
        rewrite();
    });
}
