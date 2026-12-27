#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <vector>

#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {
using bytes_t = std::vector<std::byte>;
constexpr std::size_t page = 4096;

void
put(bytes_t &wire, std::size_t offset, std::uint32_t value, unsigned width = 4)
{
    for (unsigned i = 0; i < width; ++i)
        wire.at(offset + i) = static_cast<std::byte>(value >> (8 * i));
}

struct fixture_t : base_fixture_t {
    bytes_t payload = bytes_t(3 * page, std::byte{17});
    write_object_result_t pack;
    bytes_t wire;

    fixture_t()
    {
        payload[page] = std::byte{42};
        payload[2 * page] = std::byte{43};
        pack = write_pack(*store, 12, payload).value();
        const auto encoded = encode_pack(12, payload).value();
        node_t leaf;
        leaf.slots[0] = {slot_kind_t::page, pack.id, 64 + page};
        leaf.slots[1] = {slot_kind_t::page, pack.id, 64 + 2 * page};
        wire = encode_node(leaf).value();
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

    sha256_t save_node(const bytes_t &data)
    {
        auto id = sha256(data).value();
        CHECK(store->put_immutable(immutable_kind_t::node, format_hex64(id), data));
        return id;
    }
    sha256_t pin()
    {
        commit_t c;
        c.branch = "main";
        c.op_id = mint_id128().value();
        c.root_node_id = save_node(wire);
        c.height = 1;
        c.eof = 2 * page;
        return write_commit(*store, c).value().id;
    }
};

struct traffic_t : counted_store_t {
    using counted_store_t::counted_store_t;
    unsigned gets = 0, nodes_read = 0;
    bool damage = false, damage_node = false;
    result_t<bytes_t> get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        auto data = counted_store_t::get_immutable(kind, id, limit);
        if (kind == immutable_kind_t::node) {
            ++nodes_read;
            if (damage_node && data)
                data->at(76) ^= std::byte{1};
        }
        return data;
    }
    result_t<void> get_checked_pack_range(std::string_view id, std::uint64_t total, std::uint64_t offset,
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
    auto decoded = decode_node_with_extents(f.wire, 12).value();
    CHECK(decoded.slots[1].byte_offset == 64 + 2 * page && decoded.slots[1].object_id == f.pack.id);
    CHECK(!decode_node_with_extents(f.wire, 13));
    CHECK(encode_node(decoded).value()[0] == std::byte{'H'});
    CHECK(valid_node_size(f.wire.size()));
    for (std::size_t n = 0; n < f.wire.size(); ++n)
        CHECK(!decode_node(std::span(f.wire).first(n)));
    for (auto [offset, value] : std::vector<std::pair<unsigned, unsigned>>{
             {32, 0}, {32, UINT32_MAX}, {68, 33}, {68, 0}, {72, UINT32_MAX}, {72, 0},
             {88, 256}, {88, 1}, {88, 65536}, {92, 3}, {96, 0}, {96, 2}}) {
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
    CHECK(decode_node(f.wire).value().slots.back().object_id == f.pack.id);
}

void
reads()
{
    fixture_t f;
    auto pin = f.pin();
    traffic_t calls(*f.store);
    node_cache_t shared(calls, 1);
    engine_config_t cfg;
    cfg.page_cache_max = 1;
    cfg.shared_node_cache = &shared;
    calls.damage_node = true;
    auto reader = session_t::open_commit(calls, pin, cfg).value();
    CHECK(reader->set_eoa(2 * page));
    bytes_t out(2 * page, std::byte{77});
    check_error(reader->read(0, out), errc_t::corrupt);
    CHECK(calls.gets == 0);
    calls.damage_node = false;
    check_bytes(*reader, 0, std::span(f.payload).subspan(page));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 1));
    CHECK(calls.gets == 2 && calls.nodes_read == 2);
    cfg.node_cache_max = cfg.page_cache_max = 0;
    auto other = session_t::open_commit(calls, pin, cfg).value();
    CHECK(other->set_eoa(2 * page));
    check_bytes(*other, page, std::span(f.payload).subspan(2 * page, 1));
    CHECK(calls.nodes_read == 2 && calls.gets == 3 && calls.pack_stats == 3);
    calls.damage = true;
    check_error(other->read(0, out), errc_t::corrupt);
    CHECK(out == bytes_t(2 * page, std::byte{77}));
    calls.damage = false;
    auto path = f.dir.lineage_root() / "packs" / f.pack.id_hex;
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) + 1);
    check_error(other->read(0, out), errc_t::corrupt);
    std::filesystem::resize_file(path, 64 + 3 * (page + 4) - 1);
    check_error(other->read(0, out), errc_t::short_object);
}

void
conflicting_tables()
{
    fixture_t f;
    node_t root;
    root.level = 1;
    root.slots[0] = {slot_kind_t::child, f.save_node(f.wire), 0};
    f.wire[76] ^= std::byte{1}; // Even a CRC for an unmapped ordinal must agree.
    root.slots[1] = {slot_kind_t::child, f.save_node(f.wire), 0};
    commit_t c;
    c.branch = "main";
    c.op_id = mint_id128().value();
    c.root_node_id = write_node(*f.store, root).value().id;
    c.height = 2;
    c.eof = 258 * page;
    const auto pin = write_commit(*f.store, c).value().id;
    traffic_t calls(*f.store);
    auto reader = session_t::open_commit(calls, pin, {.node_cache_max = 0}).value();
    CHECK(reader->set_eoa(c.eof));
    check_bytes(*reader, 0, std::span(f.payload).subspan(page, 1));
    bytes_t out(1);
    check_error(reader->read(256 * page, out), errc_t::corrupt);
    CHECK(calls.gets == 1);
}

void
rewrite()
{
    fixture_t f;
    const auto pin = f.pin();
    const auto prior = read_ref(*f.store, "main").value();
    CHECK(advance_ref(*f.store, "main", prior, pin).outcome == cas_outcome_t::ok);
    test_journal_t owner;
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(2 * page));
    f.payload[page + 1] = std::byte{99};
    CHECK(writer->write(1, std::span(f.payload).subspan(page + 1, 1)));
    auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    const auto head = read_commit(*f.store, format_hex64(result.commit_id)).value();
    auto bytes = f.store->get_immutable(immutable_kind_t::node, format_hex64(head.root_node_id),
                                        k_max_node_bytes).value();
    CHECK(bytes[0] == std::byte{'H'});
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
        conflicting_tables();
        rewrite();
    });
}
