#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <optional>
#include <vector>

#include "counted_store.hpp"
#include "engine_fixture.hpp"
#include "../../src/engine/radix.hpp"
#include "../../src/store/node_bundle.hpp"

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
    std::vector<std::size_t> lengths;
    std::size_t              pack_pages = 3;
    unsigned                 gets = 0, nodes_read = 0;
    bool                     damage = false, damage_node = false;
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
        CHECK(total == 64 + pack_pages * (page + 4));
        CHECK(offset >= 64 + page && offset + out.size() <= 64 + pack_pages * page);
        ++gets;
        lengths.push_back(out.size());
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
    auto      leaf = [&](unsigned ordinal) {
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
        auto wire      = encode_commit(c).value();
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
    auto       open = [&](sha256_t id, unsigned capacity, unsigned nodes = 2) {
        engine_config_t cfg;
        cfg.page_cache_max = capacity;
        cfg.node_cache_max = nodes;
        auto reader        = session_t::open_commit(calls, id, cfg).value();
        CHECK(reader->set_eoa(257 * page));
        return reader;
    };
    bytes_t out(2, std::byte{77});
    // The generic codec permits a zero-population bitmap, but a committed root cannot be empty.
    node_t empty;
    empty.level       = 1;
    auto empty_reader = open(pin_root(write_node(*f.store, empty).value().id, 2), 1);
    check_error(empty_reader->read(0, out), errc_t::corrupt);
    CHECK(out == bytes_t(2, std::byte{77}) && calls.gets == 0);

    // Keep the original ID so a digest-first reader would misclassify both truncations.
    const auto victim       = f.save_node(leaf(0));
    const auto path_to_leaf = f.dir.lineage_root() / "nodes" / format_hex64(victim);
    auto       truncated    = open(pin_root(victim, 1), 1);
    std::filesystem::resize_file(path_to_leaf, leaf(0).size() - 1);
    check_error(truncated->read(0, out), errc_t::short_object);
    std::filesystem::resize_file(path_to_leaf, k_node_header_bytes - 1);
    check_error(truncated->read(0, out), errc_t::short_object);
    CHECK(out == bytes_t(2, std::byte{77}) && calls.gets == 0);

    auto reader       = open(good, 1);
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
        auto       limited = open(good, 1, nodes);
        const auto before  = calls.nodes_read;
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
    const auto pack    = write_pack(*f.store, 12, large).value();
    auto       one     = leaf(1);
    put(one, 36, 4096);
    put(one, 40, 4095);
    put(one, 44, crc32c(std::span(large).last(page)));
    std::memcpy(one.data() + 48, pack.id.data(), 32);
    auto single =
        session_t::open_commit(*f.store, pin_root(f.save_node(one), 1), {.page_cache_max = 0}).value();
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

// A store that does not check the pack total on GET (the default) must keep the pack stat on a scoped cold
// read. The checking path is covered over the real slot store in tests/native/s3_slot_bounded.hpp.
void
scoped_stat_fallback()
{
    fixture_t f;
    bytes_t   leaf(80);
    std::memcpy(leaf.data(), "H5OSSCP1", 8);
    put(leaf, 8, 1, 2);
    put(leaf, 10, 12, 1);
    put(leaf, 12, 1, 2);
    put(leaf, 28, crc32c(std::span(leaf).first(28)));
    put(leaf, 36, 3);
    put(leaf, 40, 1);
    put(leaf, 44, crc32c(std::span(f.payload).subspan(page, page)));
    std::memcpy(leaf.data() + 48, f.pack.id.data(), 32);
    commit_t c;
    c.branch       = "main";
    c.op_id        = mint_id128().value();
    c.height       = 1;
    c.eof          = page;
    c.root_node_id = f.save_node(leaf);
    auto wire      = encode_commit(c).value();
    put(wire, 8, 3, 2);
    put(wire, 172, crc32c(std::span(wire).first(172)));
    put(wire, wire.size() - 4, crc32c(std::span(wire).first(wire.size() - 4)));
    const auto pin = sha256(wire).value();
    CHECK(f.store->put_immutable(immutable_kind_t::commit, format_hex64(pin), wire));

    traffic_t plain(*f.store);
    CHECK(!plain.checks_pack_size_on_get());
    auto reader = session_t::open_commit(plain, pin, {.page_cache_max = 0}).value();
    CHECK(reader->set_eoa(page));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 2));
    CHECK(plain.gets == 1 && plain.pack_stats == 1);

    bytes_t    out(2, std::byte{77});
    const auto path = f.dir.lineage_root() / "packs" / f.pack.id_hex;
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) - 1);
    check_error(reader->read(0, out), errc_t::short_object);
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) + 1);
    check_error(reader->read(0, out), errc_t::corrupt);
    CHECK(out == bytes_t(2, std::byte{77}));
}

// Full-depth scoped trees: every height up to the maximal partial top, holes, damage and cache limits.
void
scoped_depth()
{
    fixture_t f;
    auto      leaf = [&](unsigned slot, unsigned ordinal, unsigned pages = 3) {
        bytes_t data(80);
        std::memcpy(data.data(), "H5OSSCP1", 8);
        put(data, 8, 1, 2);
        put(data, 10, 12, 1);
        put(data, 12, 1, 2);
        put(data, 28, crc32c(std::span(data).first(28)));
        put(data, 32, slot);
        put(data, 36, pages);
        put(data, 40, ordinal);
        put(data, 44, crc32c(std::span(f.payload).subspan(ordinal * page, page)));
        std::memcpy(data.data() + 48, f.pack.id.data(), 32);
        return data;
    };
    auto pair_leaf = [](bytes_t first, const bytes_t &second) {
        first.insert(first.end(), second.begin() + k_node_header_bytes, second.end());
        put(first, 12, 2, 2);
        put(first, 28, crc32c(std::span(first).first(28)));
        return first;
    };
    auto pin_root = [&](const sha256_t &root, std::uint8_t height, std::uint64_t eof) {
        commit_t c;
        c.branch       = "main";
        c.op_id        = mint_id128().value();
        c.height       = height;
        c.eof          = eof;
        c.root_node_id = root;
        auto wire      = encode_commit(c).value();
        put(wire, 8, 3, 2);
        put(wire, 172, crc32c(std::span(wire).first(172)));
        put(wire, wire.size() - 4, crc32c(std::span(wire).first(wire.size() - 4)));
        const auto id = sha256(wire).value();
        CHECK(f.store->put_immutable(immutable_kind_t::commit, format_hex64(id), wire));
        return id;
    };
    // Leaves are keyed by logical group. Interior nodes follow the radix digits above the leaf.
    using leaves_t = std::vector<std::pair<std::uint64_t, sha256_t>>;
    auto build     = [&](auto &&self, unsigned level, std::span<const std::pair<std::uint64_t, sha256_t>> in,
                     std::uint64_t group_base) -> sha256_t {
        if (!level)
            return in.front().second;
        node_t node;
        node.level       = level;
        const auto shift = 8 * (level - 1);
        for (std::size_t i = 0; i < in.size();) {
            const auto digit = (in[i].first >> shift) & 255;
            auto       j     = i;
            while (j < in.size() && ((in[j].first >> shift) & 255) == digit)
                ++j;
            node.slots[digit] = {slot_kind_t::child, self(self, level - 1, in.subspan(i, j - i), 0), 0};
            i                 = j;
        }
        (void)group_base;
        return write_node(*f.store, node).value().id;
    };
    // `groups` are leaf indices (page / 256); the tree has `height` levels including the leaf.
    auto tree = [&](unsigned height, const leaves_t &groups) { return build(build, height - 1, groups, 0); };

    traffic_t calls(*f.store);
    auto      open = [&](const sha256_t &id, std::uint64_t eof, unsigned capacity, unsigned nodes) {
        engine_config_t cfg;
        cfg.page_cache_max = capacity;
        cfg.node_cache_max = nodes;
        cfg.index_stats    = true;
        auto reader        = session_t::open_commit(calls, id, cfg).value();
        CHECK(reader->set_eoa(eof));
        return reader;
    };
    bytes_t out(2, std::byte{77});

    // Adjacent pack ordinals within a leaf, across leaves, and separated by a logical hole.
    {
        const auto pair   = pair_leaf(leaf(0, 1), leaf(1, 2));
        const auto same   = pin_root(f.save_node(pair), 1, 2 * page);
        const auto next   = f.save_node(leaf(0, 2));
        auto       across = [&](unsigned slot) {
            return pin_root(tree(2, {{0, f.save_node(leaf(slot, 1))}, {1, next}}), 2, 257 * page);
        };
        const auto both   = std::span(f.payload).subspan(page);
        auto       expect = [&](unsigned stats, std::vector<std::size_t> lengths) {
            CHECK(calls.pack_stats == stats && calls.lengths == lengths);
            calls.pack_stats = 0;
            calls.lengths.clear();
        };
        auto cached = open(same, 2 * page, 2, 1);
        check_bytes(*cached, 0, both);
        expect(1, {2 * page});
        check_bytes(*cached, 0, both);
        expect(1, {});

        auto uncached = open(across(255), 257 * page, 0, 0);
        for (unsigned i = 0; i < 2; ++i) {
            check_bytes(*uncached, 256 * page - 1, both.subspan(page - 1, 2));
            expect(1, {2 * page});
        }
        auto    sparse = open(across(254), 257 * page, 0, 0);
        bytes_t gap(page + 2);
        gap.front() = both[page - 1];
        gap.back()  = both[page];
        check_bytes(*sparse, 255 * page - 1, gap);
        expect(2, {page, page});

        auto    retry = open(same, 2 * page, 2, 1);
        bytes_t untouched(2 * page, std::byte{77});
        calls.damage = true;
        check_error(retry->read(0, untouched), errc_t::corrupt);
        CHECK(untouched == bytes_t(2 * page, std::byte{77}));
        expect(1, {2 * page});
        calls.damage = false;
        check_bytes(*retry, 0, both);
        expect(1, {2 * page}); // Neither page from the failed run was admitted.
    }

    // The 1 MiB demand limit, not the leaf boundary after 255 pages, splits this run.
    {
        constexpr unsigned pages = 258;
        bytes_t            payload(pages * page);
        for (unsigned i = 1; i < pages; ++i)
            payload[i * page] = static_cast<std::byte>(i & 255);
        const auto pack  = write_pack(*f.store, 12, payload).value();
        auto       dense = [&](unsigned first, unsigned end) {
            auto data = leaf(0, 1);
            data.resize(k_node_header_bytes);
            put(data, 12, end - first, 2);
            put(data, 28, crc32c(std::span(data).first(28)));
            for (unsigned i = first; i < end; ++i) {
                const auto at = data.size();
                data.resize(at + k_node_slot_bytes);
                put(data, at, i % 256);
                put(data, at + 4, pages);
                put(data, at + 8, i);
                put(data, at + 12, crc32c(std::span(payload).subspan(i * page, page)));
                std::memcpy(data.data() + at + 16, pack.id.data(), 32);
            }
            return f.save_node(data);
        };
        const auto root = tree(2, {{0, dense(1, 256)}, {1, dense(256, pages)}});
        traffic_t  limited(*f.store);
        limited.pack_pages = pages;
        engine_config_t cfg;
        cfg.page_locality = page_locality_t::probe;
        auto reader       = session_t::open_commit(limited, pin_root(root, 2, payload.size()), cfg).value();
        CHECK(reader->set_eoa(payload.size()));
        check_bytes(*reader, page, std::span(payload).subspan(page));
        CHECK(limited.pack_stats == 2 && limited.lengths == std::vector<std::size_t>({256 * page, page}));
        limited.lengths.clear();
        reader->set_prefetching(true);
        check_bytes(*reader, page, std::span(payload).subspan(page));
        CHECK(limited.pack_stats == 3 && limited.lengths == std::vector<std::size_t>{257 * page});
    }

    // Highest page of each height. Height 7 is the partial top: only digits 0..15 of 256 exist.
    for (unsigned height = 1; height <= 7; ++height) {
        const std::uint64_t pages = height == 7 ? 1ULL << 52 : 1ULL << (8 * height);
        const auto          last  = pages - 1;
        const auto          eof   = height == 7 ? UINT64_MAX : (pages << 12) - 7;
        const auto          root  = tree(height, {{last / 256, f.save_node(leaf(255, 2))}});
        const auto          id    = pin_root(root, height, eof);
        for (unsigned nodes : {0u, 1u, 2u, 8u}) {
            auto reader = open(id, eof, 1, nodes);
            // The last two logical bytes, then a hole directly below the page and at zero.
            const auto tail = eof - 2;
            check_bytes(*reader, tail, std::span(f.payload).subspan(2 * page + (tail & 4095), 2));
            const auto before = calls.nodes_read;
            check_bytes(*reader, tail, std::span(f.payload).subspan(2 * page + (tail & 4095), 2));
            CHECK(calls.nodes_read == before + (nodes == 0 ? height : 0));
            const auto *stats = reader->index_stats();
            CHECK(stats && stats->fetch_depth[height] == (nodes ? 1u : 2u));
            CHECK(stats->fetch_depth[0] == (nodes ? 1u : 0u));
            CHECK(stats->distinct_regions == 1 && stats->mapped_pages[1] == 1);
            for (unsigned level = 0; level < height; ++level) {
                const auto reads = nodes ? 1u : 2u;
                CHECK(stats->lookups[level] == (level ? reads : 2u));
                CHECK(stats->misses[level] == reads && stats->store_reads[level] == reads);
                CHECK(stats->store_bytes[level] > 0);
                CHECK(!stats->rebuild_reads[level] && !stats->rebuild_bytes[level]);
                CHECK(stats->cache_nodes[level] == (level < nodes ? 1u : 0u));
                CHECK(stats->cache_bytes[level] == (level < nodes ? stats->store_bytes[level] : 0));
            }
            CHECK(stats->store_bytes[0] == (nodes ? 80u : 160u));
            check_bytes(*reader, 0, bytes_t(2));
            if (last)
                check_bytes(*reader, (last << 12) - 1, bytes_t{std::byte{}, std::byte{43}});
            if (last > 255) {
                const auto lookups = stats->lookups[0];
                check_bytes(*reader, ((last - 256) << 12) + 3, bytes_t(2));
                CHECK(stats->lookups[0] == lookups && stats->mapped_pages[0] == 2);
            }
            bytes_t beyond(1);
            CHECK(!reader->read(eof, beyond));
        }
    }
    {
        // Sparse reads spanning a hole, a mapped page and the next hole.
        const auto eof  = UINT64_MAX;
        const auto last = (1ULL << 52) - 1;
        const auto id   = pin_root(
            tree(7, {{0, f.save_node(leaf(1, 1))}, {last / 256, f.save_node(leaf(255, 2))}}), 7, eof);
        auto    r = open(id, eof, 0, 0);
        bytes_t span(3 * page, std::byte{77});
        CHECK(r->read(0, span));
        CHECK(std::ranges::equal(std::span(span).first(page), bytes_t(page)));
        CHECK(std::ranges::equal(std::span(span).subspan(page, page),
                                 std::span(f.payload).subspan(page, page)));
        CHECK(std::ranges::equal(std::span(span).last(page), bytes_t(page)));
        // Only 4095 bytes of the last page are logical; the 4096th would overflow the address space.
        bytes_t final_page(page - 1, std::byte{77});
        CHECK(r->read(last << 12, final_page));
        CHECK(std::ranges::equal(final_page, std::span(f.payload).subspan(2 * page, page - 1)));
        bytes_t over(page);
        CHECK(!r->read(last << 12, over));
    }

    // Illegal commits: heights 0 and 8, zero EOF and EOF beyond capacity are rejected at open.
    const auto good_leaf = f.save_node(leaf(0, 1));
    const auto one       = tree(1, {{0, good_leaf}});
    const auto three     = tree(3, {{0, good_leaf}});
    for (auto [root, height, eof] : std::vector<std::tuple<sha256_t, unsigned, std::uint64_t>>{
             {one, 8, page},
             {one, 1, 0},
             {one, 1, (1ULL << 20) + 1},
             {tree(2, {{0, good_leaf}}), 2, (1ULL << 28) + 1},
             {three, 3, (1ULL << 36) + 1},
             {three, 3, 0}}) {
        commit_t c;
        c.branch       = "main";
        c.op_id        = mint_id128().value();
        c.height       = height;
        c.eof          = eof ? eof : 1;
        c.root_node_id = root;
        auto wire      = encode_commit(c).value();
        put(wire, 8, 3, 2);
        if (!eof)
            for (unsigned i = 0; i < 8; ++i)
                wire[64 + i] = std::byte{};
        put(wire, 172, crc32c(std::span(wire).first(172)));
        put(wire, wire.size() - 4, crc32c(std::span(wire).first(wire.size() - 4)));
        const auto id = sha256(wire).value();
        CHECK(f.store->put_immutable(immutable_kind_t::commit, format_hex64(id), wire));
        CHECK(!session_t::open_commit(calls, id, {}));
    }
    {
        // Height zero: a scoped commit without a tree is illegal.
        commit_t c;
        c.branch  = "main";
        c.op_id   = mint_id128().value();
        c.eof     = page;
        auto wire = encode_commit(c).value();
        put(wire, 8, 3, 2);
        put(wire, 172, crc32c(std::span(wire).first(172)));
        put(wire, wire.size() - 4, crc32c(std::span(wire).first(wire.size() - 4)));
        const auto id = sha256(wire).value();
        CHECK(f.store->put_immutable(immutable_kind_t::commit, format_hex64(id), wire));
        CHECK(!session_t::open_commit(calls, id, {}));
    }

    // Damaged or illegal interior structure fails on first use and never touches a pack.
    auto child_node = [&](unsigned level, unsigned slot, const sha256_t &child,
                          slot_kind_t kind = slot_kind_t::child) {
        node_t n;
        n.level       = level;
        n.slots[slot] = {kind, child, 0};
        return write_node(*f.store, n).value().id;
    };
    const auto wrong_level = child_node(1, 0, good_leaf); // Level 1 where the root must be level 2.
    const auto mid_level   = child_node(2, 0, child_node(2, 0, good_leaf)); // Level 2 below a level 2 root.
    node_t     empty;
    empty.level = 2;
    node_t extent;
    extent.level    = 1;
    extent.slots[0] = {slot_kind_t::native_extent, f.pack.id, 64};
    const auto beyond =
        child_node(2, 3, child_node(1, 0, good_leaf)); // Child at group 768 with EOF below it.
    for (auto [root, height, eof] : std::vector<std::tuple<sha256_t, unsigned, std::uint64_t>>{
             {child_node(6, 16, tree(6, {{0, good_leaf}})), 7, UINT64_MAX}, // First illegal root digit.
             {wrong_level, 3, 2ULL << 24},
             {mid_level, 3, 2ULL << 24},
             {write_node(*f.store, empty).value().id, 3, 2ULL << 24},
             {child_node(2, 0, write_node(*f.store, extent).value().id), 3, 2ULL << 24},
             {beyond, 3, 3ULL << 24}}) {
        for (unsigned nodes : {0u, 1u, 3u}) {
            auto       reader = open(pin_root(root, height, eof), eof, 1, nodes);
            const auto gets   = calls.gets;
            check_error(reader->read(0, out), errc_t::corrupt);
            CHECK(out == bytes_t(2, std::byte{77}) && calls.gets == gets);
        }
    }
    {
        const auto eof    = 2ULL << 24;
        auto       reader = open(pin_root(three, 3, eof), eof, 1, 3);
        calls.damage_node = true;
        check_error(reader->read(0, out), errc_t::corrupt);
        calls.damage_node = false;
        check_bytes(*reader, 0, std::span(f.payload).subspan(page, 2));
    }
    {
        // A mapping past EOF inside a deep leaf, and a leaf stored under a conventional node id.
        const auto eof = 100 * page + 1;
        auto       r   = open(pin_root(tree(3, {{0, f.save_node(leaf(100, 1))}}), 3, eof), eof, 1, 1);
        check_bytes(*r, 100 * page, std::span(f.payload).subspan(page, 1));
        const auto short_eof = 100 * page;
        auto bad = open(pin_root(tree(3, {{0, f.save_node(leaf(100, 1))}}), 3, short_eof), short_eof, 1, 1);
        check_error(bad->read(0, out), errc_t::corrupt);
    }

    // Bounded node cache: counts of node reads for alternating pages of adjacent leaves at height 3.
    {
        const auto eof  = 600 * page;
        const auto root = tree(3, {{0, f.save_node(leaf(1, 1))}, {1, f.save_node(leaf(1, 2))}});
        for (auto [nodes, expected] :
             std::vector<std::pair<unsigned, unsigned>>{{0, 9}, {1, 9}, {2, 9}, {3, 5}, {4, 4}}) {
            auto       r      = open(pin_root(root, 3, eof), eof, 0, nodes);
            const auto before = calls.nodes_read;
            for (unsigned i = 0; i < 3; ++i)
                check_bytes(*r, (i % 2 ? 257 : 1) * page,
                            std::span(f.payload).subspan((i % 2 ? 2 : 1) * page, 1));
            CHECK(calls.nodes_read - before == expected);
        }
    }

    // Alternate between two subtrees. Twelve slots retain the root, both directories and nine leaves.
    {
        leaves_t groups;
        for (unsigned branch : {0u, 1u})
            for (unsigned i = 0; i < 5; ++i)
                groups.emplace_back(branch * 256 + i, f.save_node(leaf(2 * i + branch, 1)));
        const auto eof       = (groups.back().first + 1) * 256 * page;
        auto       r         = open(pin_root(tree(3, groups), 3, eof), eof, 0, 12);
        auto       read_leaf = [&](unsigned slot) {
            const auto group = (slot % 2) * 256 + slot / 2;
            check_bytes(*r, (group * 256 + slot) * page, std::span(f.payload).subspan(page, 1));
        };
        for (unsigned slot = 0; slot < 10; ++slot)
            read_leaf(slot);
        const auto *stats = r->index_stats();
        CHECK(stats->cache_nodes[2] == 1 && stats->cache_nodes[1] == 2 && stats->cache_nodes[0] == 9);
        CHECK(stats->store_reads[2] == 1 && stats->store_reads[1] == 2 && stats->store_reads[0] == 10);
        const auto before = calls.nodes_read;
        for (unsigned slot = 1; slot < 10; ++slot)
            read_leaf(slot);
        CHECK(calls.nodes_read == before);
        read_leaf(0); // Only the evicted leaf needs a store read.
        CHECK(calls.nodes_read == before + 1 && r->index_stats()->store_reads[0] == 11);
    }

    // One directory and two leaves. A hit promotes A; only a verified C may evict B.
    {
        const auto b      = f.save_node(pair_leaf(leaf(0, 2), leaf(1, 1)));
        const auto root   = tree(2, {{0, good_leaf}, {1, b}, {2, f.save_node(leaf(1, 2))}});
        const auto eof    = 514 * page;
        auto       r      = open(pin_root(root, 2, eof), eof, 0, 3);
        const auto a_byte = std::span(f.payload).subspan(page, 1);
        const auto b_byte = std::span(f.payload).subspan(2 * page, 1);
        const auto before = calls.nodes_read;
        check_bytes(*r, 0, a_byte);
        check_bytes(*r, 256 * page, b_byte);
        check_bytes(*r, 0, a_byte);
        CHECK(calls.nodes_read == before + 3);
        const auto *stats = r->index_stats();
        CHECK(stats->lookups[1] == 2 && stats->store_reads[1] == 1);
        CHECK(stats->lookups[0] == 3 && stats->misses[0] == 2 && stats->fetch_depth[0] == 1);
        CHECK(stats->cache_nodes[1] == 1 && stats->cache_nodes[0] == 2 && stats->cache_bytes[0] == 208);

        calls.damage_node = true; // The directory is warm, so this damages the incoming leaf.
        const auto packs  = calls.pack_stats;
        check_error(r->read(513 * page, out), errc_t::corrupt);
        CHECK(calls.pack_stats == packs && out == bytes_t(2, std::byte{77}));
        CHECK(r->index_stats()->cache_bytes[0] == 208);
        check_bytes(*r, 256 * page, b_byte);
        check_bytes(*r, 0, a_byte);
        calls.damage_node = false;
        check_bytes(*r, 513 * page, b_byte);
        CHECK(calls.nodes_read == before + 5);
        CHECK(r->index_stats()->cache_bytes[0] == 160);
        check_bytes(*r, page, bytes_t(1)); // Hole in A, still resident.
        CHECK(calls.nodes_read == before + 5);
        check_bytes(*r, 256 * page, b_byte);
        CHECK(calls.nodes_read == before + 6);
        CHECK(r->index_stats()->cache_bytes[0] == 208 && stats->cache_nodes[0] == 2);
    }

    // Identical leaf bytes are legal at group zero, but the second record crosses the shorter EOF.
    // A second session must re-read both nodes even with the same root and a shared cache configured.
    {
        const auto      pair = f.save_node(pair_leaf(leaf(0, 1), leaf(1, 2)));
        const auto      root = tree(2, {{0, pair}, {1, pair}});
        node_cache_t    shared(calls, 4);
        engine_config_t cfg;
        cfg.node_cache_max    = 3;
        cfg.shared_node_cache = &shared;
        cfg.index_stats       = true;
        auto full             = session_t::open_commit(calls, pin_root(root, 2, 258 * page), cfg).value();
        CHECK(full->set_eoa(258 * page));
        check_bytes(*full, 257 * page, std::span(f.payload).subspan(2 * page, 1));
        auto r = session_t::open_commit(calls, pin_root(root, 2, 257 * page), cfg).value();
        CHECK(r->set_eoa(257 * page));
        const auto before = calls.nodes_read;
        check_bytes(*r, 0, std::span(f.payload).subspan(page, 1));
        CHECK(calls.nodes_read == before + 2);
        const auto packs = calls.pack_stats;
        for (unsigned i = 0; i < 2; ++i)
            check_error(r->read(256 * page, out), errc_t::corrupt);
        CHECK(calls.nodes_read == before + 4 && calls.pack_stats == packs);
        CHECK(r->index_stats()->cache_nodes[0] == 1 && out == bytes_t(2, std::byte{77}));
    }

    // Evict the only leaf claiming ordinal 1. A later conflict in an unrequested slot still fails.
    // Its first record must not install a new, incorrect checksum for ordinal 2.
    {
        auto wrong = leaf(0, 2);
        wrong[44] ^= std::byte{1};
        auto conflict = leaf(1, 1);
        conflict[44] ^= std::byte{1};
        auto other = leaf(1, 1);
        other[48] ^= std::byte{1}; // Unrelated pack in the two intervening groups; read only holes.
        const auto filler = f.save_node(other);
        const auto bad    = f.save_node(pair_leaf(wrong, conflict));
        const auto last   = f.save_node(leaf(0, 2));
        const auto root   = tree(2, {{0, good_leaf}, {1, filler}, {2, filler}, {3, bad}, {4, last}});
        const auto eof    = 1025 * page;
        auto       r      = open(pin_root(root, 2, eof), eof, 1, 3);
        check_bytes(*r, 0, std::span(f.payload).subspan(page, 1));
        check_bytes(*r, 256 * page, bytes_t(1));
        check_bytes(*r, 512 * page, bytes_t(1));
        CHECK(r->index_stats()->cache_nodes[0] == 2);
        const auto packs = calls.pack_stats;
        check_error(r->read(768 * page, out), errc_t::corrupt);
        CHECK(calls.pack_stats == packs && r->index_stats()->cache_bytes[0] == 160);
        check_bytes(*r, 1024 * page, std::span(f.payload).subspan(2 * page, 1));
    }

    // Claims survive eviction at every height: conflicting checksums in a distant leaf are corrupt.
    for (unsigned height : {2u, 3u, 7u}) {
        for (unsigned nodes : {0u, 1u, 2u}) {
            auto bad = leaf(1, 1);
            bad[44] ^= std::byte{2};
            const auto last = height == 7 ? (1ULL << 44) - 1 : (1ULL << (8 * (height - 1))) - 1;
            const auto eof  = height == 7 ? UINT64_MAX : ((last + 1) << 20);
            const auto root = tree(height, {{0, f.save_node(leaf(1, 1))}, {last, f.save_node(bad)}});
            auto       r    = open(pin_root(root, height, eof), eof, 1, nodes);
            check_bytes(*r, page, std::span(f.payload).subspan(page, 1));
            bytes_t    one_byte(1);
            const auto before = calls.pack_stats;
            check_error(r->read((last << 20) + page, one_byte), errc_t::corrupt);
            CHECK(calls.pack_stats == before);
        }
    }
    // Truncated deep leaf: short_object rather than corrupt.
    {
        const auto victim = f.save_node(leaf(5, 1));
        const auto eof    = 6 * page;
        auto       r      = open(pin_root(tree(4, {{0, victim}}), 4, eof), eof, 0, 0);
        std::filesystem::resize_file(f.dir.lineage_root() / "nodes" / format_hex64(victim), 79);
        check_error(r->read(5 * page, out), errc_t::short_object);
    }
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
scoped_writer_runs()
{
    base_fixture_t f;
    test_journal_t owner;
    genesis_spec_t spec;
    spec.branch = "runs";
    CHECK(create_genesis(*f.store, *owner.journal, spec).status == publish_status_t::published);
    struct store_t : counted_store_t {
        using counted_store_t::counted_store_t;
        using runs_t = std::vector<std::pair<std::size_t, std::size_t>>;
        runs_t                     runs;
        std::optional<std::size_t> damage_ordinal;
        result_t<void>
        get_checked_pack_range(std::string_view id, std::uint64_t total, std::uint64_t offset,
                               std::span<std::byte> out) override
        {
            CHECK(offset >= 64 && (offset - 64) % page == 0 && out.size() % page == 0);
            CHECK(total == 64 + 18 * (page + 4) || total == 64 + 2 * (page + 4) ||
                  total == 64 + 31 * (page + 4) || total == 64 + 3 * (page + 4));
            const auto first = (offset - 64) / page;
            runs.emplace_back(first, out.size() / page);
            auto read = counted_store_t::get_immutable_range(immutable_kind_t::pack, id, offset, out);
            if (read && damage_ordinal && first <= *damage_ordinal &&
                *damage_ordinal < first + out.size() / page)
                out[(*damage_ordinal - first + 1) * page - 1] ^= std::byte{1};
            return read;
        }
        void
        expect(const runs_t &expected)
        {
            CHECK(runs == expected && pack_stats == expected.size());
            runs.clear();
            pack_stats = 0;
        }
    };
    struct gap_store_t : store_t {
        using store_t::store_t;
        bool
        allows_scoped_writer_gap() const noexcept override
        {
            return true;
        }
    } calls(*f.store);
    engine_config_t cfg;
    cfg.map_policy       = map_policy_t::scoped;
    cfg.node_cache_max   = 0;
    cfg.page_cache_max   = 32;         // Writers must still reach the store on each call.
    constexpr auto start = 250 * page; // Cross a leaf boundary inside the first run.
    constexpr auto eof   = start + 17 * page + 3;
    auto           open  = [&] {
        auto writer = session_t::open_branch_write(calls, *owner.journal, spec.branch, cfg).value();
        CHECK(writer->set_eoa(eof + page));
        return writer;
    };
    bytes_t data(eof - start);
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<std::byte>(1 + i / page);
    auto    writer = open();
    bytes_t long_run(31 * page);
    for (std::size_t i = 0; i < long_run.size(); ++i)
        long_run[i] = static_cast<std::byte>(1 + i / page);
    CHECK(writer->write(0, long_run) && writer->flush());
    CHECK(writer->write(start, data) && writer->flush());
    calls.pack_stats = 0; // Exclude the publication ledger.
    check_bytes(*writer, start + 1, std::span(data).subspan(1));
    calls.expect({{0, 16}, {16, 2}});
    CHECK(writer->set_eoa(eof) && writer->publish().status == publish_status_t::published);

    writer.reset();
    {
        // Without explicit opt-in, both reads and partial writes stop at the gap.
        store_t plain(*f.store);
        CHECK(!plain.allows_scoped_writer_gap());
        auto local = session_t::open_branch_write(plain, *owner.journal, spec.branch, cfg).value();
        CHECK(local->set_eoa(eof));
        plain.pack_stats = 0;
        bytes_t expected(data.begin(), data.begin() + 3 * page);
        std::fill_n(expected.begin() + page, page, std::byte{55});
        CHECK(local->write(start + page, std::span(expected).subspan(page, page)));
        check_bytes(*local, start, expected);
        plain.expect({{0, 1}, {2, 1}});
        CHECK(local->write(start + page - 1, bytes_t(page + 2, std::byte{88})));
        plain.expect({{0, 1}, {2, 1}});

        // Even adjacent partial edges in the same pack require separate reads by default.
        CHECK(local->write(start + 4 * page - 1, bytes_t(2, std::byte{88})));
        plain.expect({{3, 1}, {4, 1}});
    }
    {
        // Bridging the dirty ordinal would still take two requests, but transfer an extra page.
        auto overlay     = open();
        calls.pack_stats = 0;
        std::fill_n(long_run.begin() + 14 * page, page, std::byte{55});
        CHECK(overlay->write(14 * page, std::span(long_run).subspan(14 * page, page)));
        check_bytes(*overlay, 0, long_run);
        calls.expect({{0, 14}, {15, 16}});
    }

    // Distinct staged bytes make fallback to the inherited pack visible after a failed update.
    for (auto ordinal : {0u, 1u, 2u}) {
        auto    update = open();
        bytes_t expected(3 * page, std::byte{41});
        std::fill_n(expected.begin() + 2 * page, page, std::byte{43});
        CHECK(update->write(start, expected) && update->flush());
        CHECK(update->stats().staged == 3 && update->stats().packs_uploaded == 1);
        std::fill_n(expected.begin() + page, page, std::byte{55});
        CHECK(update->write(start + page, std::span(expected).subspan(page, page)));
        CHECK(update->stats().staged == 2 && update->stats().dirty == 1);
        calls.pack_stats     = 0;
        calls.damage_ordinal = ordinal;
        if (ordinal == 1)
            check_bytes(*update, start, expected);
        else {
            bytes_t out(3 * page, std::byte{77});
            check_error(update->read(start, out), errc_t::corrupt);
            CHECK(out == bytes_t(3 * page, std::byte{77}));
        }
        calls.expect({{0, 3}});
        CHECK(!update->sticky_error() && update->stats().staged == 2 && update->stats().dirty == 1);

        const bytes_t patch(page + 2, std::byte{88});
        if (ordinal == 1) {
            CHECK(update->write(start + page - 1, patch));
            CHECK(!update->stats().staged && update->stats().dirty == 3);
            std::ranges::copy(patch, expected.begin() + page - 1);
        }
        else {
            check_error(update->write(start + page - 1, patch), errc_t::corrupt);
            CHECK(update->sticky_error() && update->eof() == eof);
            CHECK(update->stats().staged == 2 && update->stats().dirty == 1);
        }
        calls.expect({{0, 3}});
        calls.damage_ordinal.reset();
        check_bytes(*update, start, expected);
        if (ordinal == 1)
            calls.expect({});
        else
            calls.expect({{0, 3}});
    }

    {
        // The dirty overlay hides its pack ordinal even when the GET includes the damaged bytes.
        auto overlay     = open();
        calls.pack_stats = 0;
        bytes_t expected(data.begin(), data.begin() + 4 * page);
        std::fill_n(expected.begin() + page, page, std::byte{55});
        CHECK(overlay->write(start + page, std::span(expected).subspan(page, page)));
        bytes_t untouched(3 * page, std::byte{77});
        for (auto ordinal : {0u, 2u}) {
            calls.damage_ordinal = ordinal;
            check_error(overlay->read(start, untouched), errc_t::corrupt);
            CHECK(untouched == bytes_t(3 * page, std::byte{77}) && !overlay->sticky_error());
            calls.expect({{0, 3}});
        }
        calls.damage_ordinal = 1;
        check_bytes(*overlay, start, std::span(expected).first(3 * page));
        calls.expect({{0, 3}});
        std::fill_n(expected.begin() + 2 * page, page, std::byte{66});
        CHECK(overlay->write(start + 2 * page, std::span(expected).subspan(2 * page, page)));
        check_bytes(*overlay, start, expected);
        calls.expect({{0, 1}, {3, 1}});
    }

    // A bad partial boundary must leave even the fully overwritten middle page untouched.
    for (auto ordinal : {0u, 2u}) {
        auto update          = open();
        calls.pack_stats     = 0;
        calls.damage_ordinal = ordinal;
        check_error(update->write(start + page - 1, bytes_t(page + 2, std::byte{88})), errc_t::corrupt);
        calls.expect({{0, 3}});
        CHECK(update->sticky_error() && !update->stats().dirty && !update->stats().staged);
        CHECK(update->eof() == eof);
        calls.damage_ordinal.reset();
        check_bytes(*update, start, std::span(data).first(3 * page));
        calls.expect({{0, 3}});
    }
    for (auto gap : {1u, 2u}) {
        auto update          = open();
        calls.pack_stats     = 0;
        calls.damage_ordinal = 1;
        const bytes_t patch(gap * page + 2, std::byte{88});
        CHECK(update->write(start + page - 1, patch));
        if (gap == 1)
            calls.expect({{0, 3}});
        else
            calls.expect({{0, 1}, {3, 1}});
        bytes_t expected(data.begin(), data.begin() + (gap + 2) * page);
        std::ranges::copy(patch, expected.begin() + page - 1);
        check_bytes(*update, start, expected);
        calls.expect({});
    }

    calls.damage_ordinal.reset();
    writer           = open();
    calls.pack_stats = 0;
    data.resize(data.size() + page); // Zero beyond logical EOF.
    check_bytes(*writer, start, data);
    calls.expect({{0, 16}, {16, 2}});
    calls.damage_ordinal = 17; // Last byte of the second run, in the invisible EOF suffix.
    bytes_t out(data.size(), std::byte{77});
    check_error(writer->read(start, out), errc_t::corrupt);
    CHECK(out == bytes_t(data.size(), std::byte{77}) && !writer->sticky_error());
    calls.expect({{0, 16}, {16, 2}});
    calls.damage_ordinal.reset();
    check_bytes(*writer, start + page - 1, std::span(data).subspan(page - 1, 2));
    calls.expect({{0, 2}});

    CHECK(writer->set_eoa(start + 9 * page) && writer->truncate());
    CHECK(writer->set_eoa(eof + page) && writer->truncate());
    std::fill(data.begin() + 9 * page, data.end(), std::byte{});
    std::fill_n(data.begin() + 2 * page, 2 * page, std::byte{55});
    CHECK(writer->write(start + 2 * page, std::span(data).subspan(2 * page, 2 * page)) && writer->flush());
    std::fill_n(data.begin() + 6 * page, page, std::byte{66});
    CHECK(writer->write(start + 6 * page, std::span(data).subspan(6 * page, page)));
    calls.pack_stats = 0;
    check_bytes(*writer, start, data);
    calls.expect({{0, 2}, {0, 2}, {4, 5}});
    calls.damage_ordinal = 1;
    check_error(writer->read(start + 2 * page, std::span(out).first(2 * page)), errc_t::corrupt);
    CHECK(out == bytes_t(data.size(), std::byte{77}) && !writer->sticky_error());
    calls.expect({{0, 2}});
}

// W1: opt-in scoped creation through the production writer, starting from an empty genesis.
void
scoped_writer()
{
    base_fixture_t f;
    test_journal_t owner;
    genesis_spec_t spec;
    spec.branch = "scoped";
    CHECK(create_genesis(*f.store, *owner.journal, spec).status == publish_status_t::published);

    engine_config_t scoped_cfg;
    scoped_cfg.map_policy = map_policy_t::scoped;
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, "scoped", scoped_cfg).value();

    // Partial pages in three leaves: page 1 (leaf 0), page 300 (leaf 1) and page 66000 (leaf 257, height 3).
    struct piece_t {
        std::uint64_t page, offset;
        std::size_t   len;
        std::uint8_t  fill;
    };
    const std::array<piece_t, 4> pieces{
        {{1, 10, 100, 0x11}, {1, 4000, 96, 0x12}, {300, 0, 1, 0x21}, {66000, page - 7, 4, 0x31}}};
    const std::uint64_t eof = 66001 * page - 3;
    CHECK(writer->set_eoa(eof));
    for (const auto &p : pieces) {
        const bytes_t data(p.len, std::byte{p.fill});
        CHECK(writer->write(p.page * page + p.offset, data));
    }
    CHECK(writer->truncate());
    CHECK(writer->flush());
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    const auto head = read_commit(*f.store, format_hex64(result.commit_id)).value();
    CHECK(head.scoped && head.height == 3 && head.eof == eof);
    CHECK(!encode_commit(head)); // A scoped commit has no conventional encoding.

    auto verify = [&](session_t &reader) {
        CHECK(reader.set_eoa(66001 * page));
        check_bytes(reader, eof, bytes_t(3));
        for (const auto &p : pieces)
            check_bytes(reader, p.page * page + p.offset, bytes_t(p.len, std::byte{p.fill}));
        // Unwritten parts of partially written pages, and wholly unmapped pages, read as zero.
        check_bytes(reader, 1 * page, bytes_t(10));
        check_bytes(reader, 1 * page + 110, bytes_t(4000 - 110));
        check_bytes(reader, 300 * page + 1, bytes_t(page - 1));
        check_bytes(reader, 66000 * page, bytes_t(page - 7));
        check_bytes(reader, 0, bytes_t(page));
        check_bytes(reader, 2 * page, bytes_t(298 * page));
        check_bytes(reader, 301 * page, bytes_t(page));
        check_bytes(reader, 65999 * page, bytes_t(page));
        // A read spanning a hole, the mapped byte and the next hole.
        bytes_t span(3 * page, std::byte{77});
        CHECK(reader.read(299 * page, span));
        bytes_t expect(3 * page);
        expect[page] = std::byte{0x21};
        CHECK(span == expect);
    };
    auto by_commit = session_t::open_commit(*f.store, result.commit_id, {}).value();
    verify(*by_commit);
    engine_config_t cached;
    cached.page_cache_max = 4;
    cached.node_cache_max = 0;
    auto uncached         = session_t::open_commit(*f.store, result.commit_id, cached).value();
    verify(*uncached);
    auto by_branch = session_t::open_branch_read(*f.store, "scoped", {}).value();
    verify(*by_branch);
}

// Only explicit scoped writers may update a scoped head, and bundle stores cannot use that policy.
void
scoped_writer_refusals()
{
    base_fixture_t f;
    test_journal_t owner;
    genesis_spec_t spec;
    spec.branch = "scoped";
    CHECK(create_genesis(*f.store, *owner.journal, spec).status == publish_status_t::published);
    engine_config_t scoped_cfg;
    scoped_cfg.map_policy = map_policy_t::scoped;
    struct bundle_store_test_t : counted_store_t, bundle_store_t {
        using counted_store_t::counted_store_t;
        bool
        uses_bundle() const noexcept override
        {
            return true;
        }
        bool
        bundle_readback() const noexcept override
        {
            return false;
        }
    } bundled(*f.store);
    auto reject_bundle = [&] {
        check_error(session_t::open_branch_write(bundled, *owner.journal, "scoped", scoped_cfg),
                    errc_t::invalid_argument, reason_t::bad_config);
        CHECK(bundled.reads == 0 && bundled.writes() == 0);
    };
    reject_bundle(); // Also reject when starting from an empty native map.
    {
        auto writer = session_t::open_branch_write(*f.store, *owner.journal, "scoped", scoped_cfg).value();
        CHECK(writer->set_eoa(page));
        CHECK(writer->write(5, bytes_t(3, std::byte{9})));
        CHECK(writer->truncate());
        CHECK(writer->publish().status == publish_status_t::published);
    }
    const auto before = read_ref(*f.store, "scoped").value();
    reject_bundle();
    for (auto policy : {map_policy_t::fixed, map_policy_t::hybrid}) {
        engine_config_t cfg;
        cfg.map_policy = policy;
        check_error(session_t::open_branch_write(*f.store, *owner.journal, "scoped", cfg),
                    errc_t::unsupported, reason_t::read_only);
    }
    check_error(session_t::open_branch_write(*f.store, *owner.journal, "scoped", {}), errc_t::unsupported,
                reason_t::read_only);
    CHECK(read_ref(*f.store, "scoped").value() == before); // Refusal changed nothing.

    auto reader = session_t::open_branch_read(*f.store, "scoped", {}).value();
    CHECK(reader->set_eoa(page));
    bytes_t expect(12);
    std::fill_n(expect.begin() + 5, 3, std::byte{9});
    check_bytes(*reader, 0, expect);
}

// Exclude publication readback of newly staged objects from inherited traffic.
struct update_store_t : counted_store_t {
    using counted_store_t::counted_store_t;
    std::vector<std::string> inherited_nodes;
    unsigned                 inherited_pack_reads = 0;

    void
    record(immutable_kind_t kind, std::string_view id)
    {
        if (std::ranges::any_of(puts, [&](const auto &p) { return p.kind == kind && p.id == id; }))
            return;
        if (kind == immutable_kind_t::node)
            inherited_nodes.emplace_back(id);
        if (kind == immutable_kind_t::pack)
            ++inherited_pack_reads;
    }
    result_t<bytes_t>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        record(kind, id);
        return counted_store_t::get_immutable(kind, id, limit);
    }
    // The default checked pack read also dispatches through this range method.
    result_t<void>
    get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        record(kind, id);
        return counted_store_t::get_immutable_range(kind, id, offset, out);
    }
};

void
scoped_updates()
{
    base_fixture_t  f;
    test_journal_t  owner;
    genesis_spec_t  spec;
    engine_config_t cfg;
    cfg.map_policy = map_policy_t::scoped;
    spec.branch    = "updates";
    CHECK(create_genesis(*f.store, *owner.journal, spec).status == publish_status_t::published);
    auto open = [&](object_store_t &store, std::uint64_t size) {
        auto writer = session_t::open_branch_write(store, *owner.journal, spec.branch, cfg).value();
        CHECK(writer->set_eoa(size));
        return writer;
    };
    auto publish = [&](session_t &writer, bool mapped = true) {
        const auto parent = writer.pinned_commit();
        const auto size   = writer.eof();
        const auto result = writer.publish();
        CHECK(result.status == publish_status_t::published);
        CHECK(read_ref(*f.store, spec.branch).value().head.tip_commit_id == result.commit_id);
        const auto head = read_commit(*f.store, format_hex64(result.commit_id)).value();
        CHECK(head.parent_id == parent && head.eof == size);
        CHECK(head.scoped == mapped);
        if (!mapped)
            CHECK(head.height == 0 && head.root_node_id == sha256_t{});
        return result.commit_id;
    };
    constexpr auto near_leaf = 256 * page;
    constexpr auto far_leaf  = 65536 * page;
    constexpr auto eof       = far_leaf + page;
    auto           snapshot  = [&](const sha256_t &id, std::uint64_t size) {
        auto reader = session_t::open_commit(*f.store, id, {}).value();
        CHECK(reader->eof() == size && reader->set_eoa(eof));
        return reader;
    };
    const bytes_t neighbor(page, std::byte{11}), near_data(page, std::byte{22}),
        far_data(page, std::byte{33});
    std::vector<std::pair<sha256_t, bytes_t>> history;
    bytes_t                                   expected(page, std::byte{44});
    {
        auto writer = open(*f.store, eof);
        CHECK(writer->write(0, expected));
        CHECK(writer->write(page, neighbor));
        CHECK(writer->write(near_leaf, near_data));
        CHECK(writer->write(far_leaf, far_data));
        CHECK(writer->truncate());
        history.emplace_back(publish(*writer), expected);
    }

    // Page zero shares its leaf with page one and its directory with the next leaf.
    auto path = [&](const sha256_t &id) {
        const auto head = read_commit(*f.store, format_hex64(id)).value();
        CHECK(head.height == 3);
        const auto root = read_node(*f.store, format_hex64(head.root_node_id)).value();
        const auto dir  = read_node(*f.store, format_hex64(root.slots[0].object_id)).value();
        CHECK(root.slots[1].kind == slot_kind_t::child && dir.slots[1].kind == slot_kind_t::child);
        return std::array{head.root_node_id, root.slots[0].object_id, dir.slots[0].object_id,
                          root.slots[1].object_id, dir.slots[1].object_id};
    };
    for (auto fill : {std::byte{55}, std::byte{66}}) {
        const auto     before = path(history.back().first);
        update_store_t calls(*f.store);
        auto           writer = open(calls, eof);
        std::ranges::fill(expected, fill);
        CHECK(writer->write(0, expected) && writer->flush());
        const auto id = publish(*writer);
        history.emplace_back(id, expected);
        CHECK(calls.inherited_pack_reads == 0 && calls.external_reads == 0);
        const auto after = path(id);
        // Re-uploading an unchanged object keeps the same digest, so check the PUTs directly.
        auto put_count = [&](immutable_kind_t kind, const sha256_t &digest) {
            const auto hex = format_hex64(digest);
            return std::ranges::count_if(calls.puts,
                                         [&](const auto &p) { return p.kind == kind && p.id == hex; });
        };
        CHECK(calls.puts.size() == 5 &&
              calls.pack_sizes == std::vector<std::size_t>{k_pack_header_bytes + page + 4});
        CHECK(put_count(immutable_kind_t::commit, id) == 1);
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(put_count(immutable_kind_t::node, after[i]) == 1);
            CHECK(before[i] != after[i]);
            CHECK(std::ranges::find(calls.inherited_nodes, format_hex64(before[i])) !=
                  calls.inherited_nodes.end());
        }
        CHECK(before[3] == after[3] && before[4] == after[4]);
        for (const auto &id : calls.inherited_nodes)
            CHECK(id == format_hex64(before[0]) || id == format_hex64(before[1]) ||
                  id == format_hex64(before[2]));
    }
    {
        auto writer = open(*f.store, eof);
        for (auto offset : {8u, 12u}) {
            const bytes_t patch(8, static_cast<std::byte>(offset));
            CHECK(writer->write(offset, patch) && writer->flush());
            std::ranges::copy(patch, expected.begin() + offset);
            check_bytes(*writer, 0, expected);
        }
        history.emplace_back(publish(*writer), expected);
    }

    constexpr auto cut    = page + 37;
    auto           resize = [&](std::uint64_t size, bool mapped = true) {
        auto writer = open(*f.store, size);
        CHECK(writer->truncate() && writer->eof() == size);
        return publish(*writer, mapped);
    };
    const auto shortened = resize(cut);
    const auto restored  = resize(eof);
    bytes_t    prefix    = neighbor;
    std::fill(prefix.begin() + 37, prefix.end(), std::byte{});
    for (const auto &id : {shortened, restored}) {
        auto reader = snapshot(id, id == shortened ? cut : eof);
        check_bytes(*reader, 0, expected);
        check_bytes(*reader, page, prefix);
        check_bytes(*reader, near_leaf, bytes_t(page));
        check_bytes(*reader, far_leaf, bytes_t(page));
    }
    // Populate a hole in a new directory after re-extension, then drop the entire tree.
    constexpr auto sparse = 32768 * page;
    bytes_t        sparse_page(page);
    sparse_page[17] = std::byte{77};
    sha256_t sparse_id;
    {
        auto writer = open(*f.store, eof);
        CHECK(writer->write(sparse + 17, std::span(sparse_page).subspan(17, 1)));
        sparse_id = publish(*writer);
    }
    const auto empty = resize(0, false);
    {
        auto writer = open(*f.store, eof);
        CHECK(writer->truncate());
        CHECK(writer->write(far_leaf + 7, bytes_t(1, std::byte{88})));
        publish(*writer);
    }
    auto latest = session_t::open_branch_read(*f.store, spec.branch, {}).value();
    CHECK(latest->eof() == eof && latest->set_eoa(eof));
    check_bytes(*latest, 0, bytes_t(2 * page));
    check_bytes(*latest, sparse, bytes_t(page));
    bytes_t tail(page);
    tail[7] = std::byte{88};
    check_bytes(*latest, far_leaf, tail);

    // Trimming the only mapped page leaves a conventional empty root with a nonzero EOF.
    const auto holes    = resize(cut, false);
    auto       reopened = session_t::open_branch_read(*f.store, spec.branch, {}).value();
    CHECK(reopened->pinned_commit() == holes && reopened->eof() == cut && reopened->set_eoa(cut));
    check_bytes(*reopened, 0, bytes_t(cut));

    auto zero = snapshot(empty, 0);
    check_bytes(*zero, 0, bytes_t(2 * page));
    check_bytes(*zero, sparse, bytes_t(page));
    check_bytes(*zero, far_leaf, bytes_t(page));
    auto prior = snapshot(sparse_id, eof);
    check_bytes(*prior, page, prefix);
    check_bytes(*prior, sparse, sparse_page);
    check_bytes(*prior, far_leaf, bytes_t(page));
    for (const auto &[id, data] : history) {
        auto reader = snapshot(id, eof);
        check_bytes(*reader, 0, data);
        check_bytes(*reader, page, neighbor);
        check_bytes(*reader, near_leaf, near_data);
        check_bytes(*reader, sparse, bytes_t(page));
        check_bytes(*reader, far_leaf, far_data);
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
        scoped_stat_fallback();
        scoped_depth();
        conflicting_tables();
        size_limit();
        import_layout();
        same_id_overwrite();
        downgrade();
        scoped_writer_runs();
        scoped_writer();
        scoped_writer_refusals();
        scoped_updates();
        rewrite();
    });
}
