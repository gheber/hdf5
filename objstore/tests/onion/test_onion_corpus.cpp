#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>

#include "test_journal.hpp"
#include "counted_store.hpp"
#include "objstore/local_store.hpp"
#include "objstore/onion.hpp"
#include "onion_fixtures.hpp"
#include "store_test_process.hpp"

using namespace objstore;
using namespace objstore_test;
using namespace onion_fixtures;

namespace {
using enum onion_rejection_t;
using enum onion_structure_t;
using std::byte;
using std::size_t;
using std::uint64_t;
using wire::put;
using wire::seal;
namespace fs            = std::filesystem;
constexpr auto base_key = "seed.h5";
constexpr auto side_key = "seed.h5.onion";

// `test_onion_corpus --manifest` prints the deterministic inputs and flat oracles.
// Sparse images are hashed in compact form (the virtual gap is not materialized).
std::ostringstream manifest;
void
pin(std::string_view name, const bytes_t &bytes)
{
    manifest << sha256_hex(bytes).value() << "  " << bytes.size() << "  " << name << '\n';
}

struct store_t {
    scratch_dir_t                  dir{"onion_corpus"};
    std::unique_ptr<local_store_t> local =
        local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    fs::path path = dir.external_root() / base_key;

    onion_import_spec_t
    install(const fixture_t &f) const
    {
        f.write_pair(path);
        onion_import_spec_t s{{side_key, {}, f.sidecar.size(), {}}, {}, 1, "corpus"};
        if (!f.base.empty())
            s.base = commit_base_binding_t{base_key, {}, f.base.size(), {}};
        return s;
    }
};

void
compare(object_store_t &store, const sha256_t &id, const bytes_t &expected,
        const engine_config_t &config = {})
{
    size_t pos = 0;
    CHECK(export_commit(store, id, config, [&](std::span<const byte> part) -> result_t<void> {
        CHECK(part.size() <= expected.size() - pos);
        CHECK(std::equal(part.begin(), part.end(), expected.begin() + pos));
        pos += part.size();
        return {};
    }));
    CHECK(pos == expected.size());
}

void
reject(object_store_t &store, const onion_import_spec_t &s, onion_rejection_t reason, onion_location_t at)
{
    counted_store_t calls(store);
    auto            result = import_onion(calls, s);
    CHECK(!result && calls.puts.empty() && !calls.writes() && !calls.ref_reads);
    const auto &e = result.error();
    CHECK(std::get<onion_rejection_t>(e.cause) == reason);
    CHECK(e.where.structure == at.structure && e.where.offset == at.offset);
    CHECK(e.where.slot == at.slot && e.where.entry == at.entry);
    if (reason == locked)
        CHECK(calls.ranges.size() == 1 && calls.ranges.front().length == 40);
}

void
pairing()
{
    store_t    store;
    const auto f   = make_hdf5(layout_t::unaligned);
    auto       s   = store.install(f);
    auto       bad = s;
    bad.base.reset();
    reject(*store.local, bad, inconsistent, {header, 12});
    for (auto size : {8u, 6063u, 6065u}) {
        bad            = s;
        bad.base->size = size;
        reject(*store.local, bad, inconsistent, {header, 12});
        fs::resize_file(store.path, size);
        bytes_t resized(size);
        CHECK(fs::file_size(store.path) == size);
        CHECK(store.local->get_external_range({base_key, {}}, 0, resized));
        pin("resized-" + std::to_string(size) + ".base", resized);
        reject(*store.local, s, inconsistent, {header, 12});
    }
    CHECK(fs::remove(store.path));
    counted_store_t calls(*store.local);
    const auto      missing = import_onion(calls, s);
    CHECK(!missing && std::get<objstore::error_t>(missing.error().cause).code == errc_t::not_found);
    CHECK(!calls.writes() && calls.puts.empty());

    auto free = make_hdf5(layout_t::scratch);
    s         = store.install(free);
    CHECK(fs::file_size(store.path) == 8);
    s.public_revision = 0;
    reject(*store.local, s, inconsistent, {header, 12});
    s.public_revision = 1;
    s.base            = commit_base_binding_t{base_key, {}, 8, {}};
    reject(*store.local, s, inconsistent, {header, 12});
    // Even a matching declared and actual origin of eight is not a real base.
    put(free.sidecar, 12, 8);
    seal(free.sidecar, 0, 40);
    free.write_pair(store.path);
    pin("marker-as-base", free.sidecar);
    reject(*store.local, s, inconsistent, {header, 12});
}

// Two cumulative maps share the slice at 75. Only the first includes pages 1
// (over nonzero base) and 5 (over a hole). The second ends inside page 6.
fixture_t
omitted(bool paired)
{
    fixture_t f{32, bytes_t(paired ? 128 : 0, byte{0xb1}), bytes_t(43), {}};
    for (unsigned value : {1, 3, 5, 6})
        f.sidecar.insert(f.sidecar.end(), 32, byte(value));
    wire::finish(f.sidecar, 32, f.base.size(),
                 {{199, {{32, 43}, {96, 75}, {160, 107}}}, {199, {{96, 75}, {192, 139}}}});
    return f;
}

void
omissions()
{
    for (bool paired : {true, false}) {
        auto              f    = omitted(paired);
        const std::string name = paired ? "paired" : "base-free";
        pin(name + ".onion", f.sidecar);
        if (paired)
            pin(name + ".base", f.base);
        store_t store;
        auto    s = store.install(f);
        for (unsigned n : {1, 2}) {
            s.public_revision = n;
            auto expected     = f.base;
            expected.resize(199);
            std::fill_n(expected.begin() + 96, 32, byte{3});
            if (n == 1) {
                std::fill_n(expected.begin() + 32, 32, byte{1});
                std::fill_n(expected.begin() + 160, 32, byte{5});
            }
            else
                std::fill_n(expected.begin() + 192, 7, byte{6});
            pin(name + ".r" + std::to_string(n), expected);
            const auto id = import_onion(*store.local, s).value();
            const auto c  = read_commit(*store.local, format_hex64(id)).value();
            CHECK(c.height == 1 && !c.parent_id && c.base_limit == f.base.size());
            const auto leaf = read_node(*store.local, format_hex64(c.root_node_id)).value();
            for (unsigned i : {1, 5})
                CHECK(leaf.slots[i].kind == (n == 1 ? slot_kind_t::external_page : slot_kind_t::empty));
            CHECK(leaf.slots[3].byte_offset == 75);
            compare(*store.local, id, expected);
        }
    }
}

void
mutations()
{
    const auto clean = omitted(false);
    // First record at 171, second at 304. Corrupt the unselected second.
    constexpr size_t a = 304, h = 417, p = h + 36, e = a + 84;
    CHECK(clean.sidecar.size() == h + 60);
    store_t store;
    auto    check = [&](const char *name, const fixture_t &f, onion_rejection_t why, onion_location_t at) {
        pin(name, f.sidecar);
        try {
            reject(*store.local, store.install(f), why, at);
        }
        catch (...) {
            std::cerr << "Mutation: " << name << '\n';
            throw;
        }
    };
    // Repair inner and outer sums, except the specific checksum under test.
    auto change = [&](const char *name, size_t pos, uint64_t value, unsigned width, onion_rejection_t why,
                      onion_location_t at) {
        auto  f = clean;
        auto &b = f.sidecar;
        put(b, pos, value, width);
        if (pos >= p && pos < p + 16)
            seal(b, p, 20);
        if (pos >= e && pos < e + 16)
            seal(b, e, 20);
        if (pos < 36)
            seal(b, 0, 40);
        if (pos >= a && pos < h - 4)
            seal(b, a, h - a);
        if (pos >= h && pos < h + 56)
            seal(b, h, 60);
        check(name, f, why, at);
    };
    change("header-magic", 0, 0, 1, malformed, {header, 0});
    change("history-magic", h, 0, 1, malformed, {history, h});
    change("record-magic", a, 0, 1, malformed, {record, a, 1});
    change("header-sum", 36, 0, 4, malformed, {header, 36});
    change("history-sum", h + 56, 0, 4, malformed, {history, h + 56});
    change("pointer-sum", p + 16, 0, 4, malformed, {pointer, p + 16, 1});
    change("record-sum", h - 4, 0, 4, malformed, {record, h - 4, 1});
    change("entry-sum", e + 16, 0, 4, malformed, {entry, e + 16, 1, 1});
    change("lock", 5, 1, 1, locked, {header, 5});
    change("flags", 7, 128, 1, unsupported, {header, 5});
    change("header-version", 4, 2, 1, unsupported, {header, 4});
    change("history-version", h + 4, 257, 4, unsupported, {history, h + 4});
    change("record-version", a + 4, 65537, 4, unsupported, {record, a + 4, 1});
    change("zero-page", 8, 0, 4, unsupported, {header, 8});
    change("small-page", 8, 16, 4, unsupported, {header, 8});
    change("large-page", 8, 131072, 4, unsupported, {header, 8});
    change("irregular-page", a + 48, 48, 4, unsupported, {record, a + 48, 1});
    change("page-disagreement", a + 48, 64, 4, inconsistent, {record, a + 48, 1});
    change("history-overflow", 28, UINT64_MAX, 8, malformed, {header, 28});
    change("history-count", h + 8, UINT64_MAX, 8, malformed, {history, h + 8});
    change("record-overflow", p + 8, UINT64_MAX, 8, malformed, {pointer, p + 8, 1});
    change("entry-count", a + 52, UINT64_MAX, 8, malformed, {record, a + 52, 1});
    change("comment-length", a + 60, UINT32_MAX, 4, malformed, {record, a + 60, 1});
    change("history-prefix", 28, 15, 8, malformed, {header, 28});
    change("record-prefix", p + 8, 63, 8, malformed, {pointer, p + 8, 1});
    change("record-tail", p + 8, h - a - 1, 8, malformed, {record, a + 52, 1});
    change("header-overlap", 20, 39, 8, malformed, {header, 20});
    change("record-overlap", p, a - 1, 8, malformed, {pointer, p, 1});
    change("history-overlap", p, a + 1, 8, malformed, {pointer, p, 1});
    change("slice-overlap", e + 8, 140, 8, malformed, {entry, e + 8, 1, 1});
    change("slice-overflow", e + 8, UINT64_MAX - 1, 8, malformed, {entry, e + 8, 1, 1});
    change("slot-number", a + 8, 0, 8, inconsistent, {record, a + 8, 1});
    change("duplicate", e, 96, 8, inconsistent, {entry, e, 1, 1});
    change("descending", e, 64, 8, inconsistent, {entry, e, 1, 1});
    change("misaligned", e, 193, 8, inconsistent, {entry, e, 1, 1});
    change("at-eof", a + 40, 192, 8, inconsistent, {entry, e, 1, 1});
    auto f = clean;
    f.sidecar.pop_back();
    check("history-tail", f, malformed, {header, 28});
    f.sidecar.resize(39);
    check("header-prefix", f, malformed, {header, 0});
    // Put the last payload after live metadata. Its seven visible bytes fit,
    // but the required physical page is one byte short (no overlap).
    f = clean;
    put(f.sidecar, e + 8, f.sidecar.size());
    seal(f.sidecar, e, 20);
    seal(f.sidecar, a, h - a);
    f.sidecar.resize(f.sidecar.size() + 31);
    check("short-slice", f, malformed, {entry, e + 8, 1, 1});
}

void
streaming()
{
    store_t     store;
    fixture_t   f{65536, {}, bytes_t(40 + 65536, byte{0x91}), bytes_t(7, byte{0x91})};
    std::string comment(256 * 1024 + 1, 'x');
    comment[13]    = '\0';
    comment.back() = 'z';
    wire::finish(f.sidecar, 65536, 0, {{7, {{0, 40}}, comment}, {93, {}}});
    pin("long-comment", f.sidecar);
    auto            s = store.install(f);
    counted_store_t calls(*store.local);
    auto            id = import_onion(calls, s).value();
    for (const auto &r : calls.ranges)
        CHECK(r.length <= 256 * 1024 && (r.offset == 0 || r.offset >= 65576));
    compare(*store.local, id, f.expected);
    s.public_revision = 2;
    id                = import_onion(*store.local, s).value();
    CHECK(read_commit(*store.local, format_hex64(id)).value().height == 0);
    compare(*store.local, id, bytes_t(93));
    f.sidecar[65576 + 84 + comment.size() - 1] ^= byte{1};
    pin("comment-tail", f.sidecar);
    reject(*store.local, store.install(f), malformed, {record, 65576 + 84 + comment.size(), 0});

    // The first entry of the next 16 KiB parser batch repeats its predecessor.
    constexpr size_t boundary = 16384 / 20;
    wire::revision_t rev{32 * (boundary + 1), {}};
    for (size_t i = 0; i <= boundary; ++i)
        rev.entries.emplace_back(32 * std::min(i, boundary - 1), 40);
    f.sidecar.resize(72);
    wire::finish(f.sidecar, 32, 0, {rev});
    pin("duplicate-across-reads", f.sidecar);
    reject(*store.local, store.install(f), inconsistent, {entry, 72 + 64 + 20 * boundary, 0, boundary});
}

// Two virtual objects with distinct low aliases. The compact sidecar contains
// the header and the high suffix; never allocate or hash a multi-GiB hole.
struct sparse_t : observed_store_t {
    using observed_store_t::observed_store_t;
    static constexpr uint64_t gap  = uint64_t{1} << 32;
    bytes_t                   side = bytes_t(72, byte{0x5a});
    result_t<object_meta_t>
    stat_external(const external_ref_t &ext) override
    {
        return object_meta_t{gap + (ext.key == side_key ? side.size() : 128), {}};
    }
    result_t<void>
    get_external_range(const external_ref_t &ext, uint64_t offset, std::span<byte> out) override
    {
        if (ext.key == base_key)
            std::ranges::fill(out, offset >= gap ? byte{0xab} : byte{0xcd});
        else if (offset >= 40 && offset < gap)
            std::ranges::fill(out, byte{0xee});
        else {
            const auto pos = offset >= gap ? offset - gap : offset;
            CHECK(pos + out.size() <= side.size());
            std::copy_n(side.begin() + pos, out.size(), out.begin());
        }
        return {};
    }
};

void
wide()
{
    store_t        store;
    sparse_t       sparse(*store.local);
    constexpr auto g = sparse_t::gap;
    wire::finish(sparse.side, 32, g + 128, {{g + 64, {{g + 32, 40}}, "odd", g + 7}}, 0, g);
    pin("wide.compact", sparse.side);
    onion_import_spec_t s{{side_key, {}, g + sparse.side.size(), {}},
                          commit_base_binding_t{base_key, {}, g + 128, {}},
                          1,
                          "wide"};
    counted_store_t     calls(sparse);
    const auto          id = import_onion(calls, s).value();
    for (const auto &r : calls.ranges)
        CHECK(r.source.key == side_key && (r.offset == 0 || r.offset >= g + 72));
    const auto c = read_commit(sparse, format_hex64(id)).value();
    CHECK(c.eof == g + 64 && c.base_limit == g + 64);
    CHECK(c.provenance == "onion-v1;public=1;raw-parent=4294967303;pair=canonical");
    auto reader = session_t::open_commit(sparse, id, {}).value();
    CHECK(reader->set_eoa(g + 64));
    bytes_t out(32);
    CHECK(reader->read(32, out) && out == bytes_t(32, byte{0xcd}));
    CHECK(reader->read(g, out) && out == bytes_t(32, byte{0xab}));
    CHECK(reader->read(g + 32, out) && out == bytes_t(32, byte{0x5a}));
    put(sparse.side, 28, g + 40);
    seal(sparse.side, 0, 40);
    pin("wide-length.compact", sparse.side);
    reject(sparse, s, malformed, {header, 28});
}

void
growth(store_t &fixture, const sha256_t &id, const fixture_t &f)
{
    objstore_test::test_journal_t owner;
    auto                         &store = *fixture.local;
    for (size_t delta : {3, 1024, 0}) {
        const auto branch = "grow" + std::to_string(delta);
        CHECK(fork_branch(store, *owner.journal, id, branch).status == publish_status_t::published);
        auto writer   = session_t::open_branch_write(store, *owner.journal, branch, {}).value();
        auto expected = f.expected;
        expected.resize(expected.size() + (delta ? delta + 1 : 2048));
        CHECK(writer->set_eoa(expected.size()));
        if (delta) {
            expected.back() = byte{0x31};
            CHECK(writer->write(expected.size() - 1, std::span(expected).last(1)));
        }
        else
            CHECK(writer->truncate());
        bytes_t out(expected.size());
        CHECK(writer->read(0, out) && out == expected);
        CHECK(writer->flush() && writer->read(0, out) && out == expected);
        const auto result = writer->publish();
        CHECK(result.status == publish_status_t::published);
        writer.reset();
        children_t children;
        children.start([&] {
            auto reopened =
                local_store_t::open({fixture.dir.lineage_root(), fixture.dir.external_root(), false}).value();
            CHECK(read_ref(*reopened, branch).value().head.tip_commit_id == result.commit_id);
            compare(*reopened, result.commit_id, expected);
        });
        children.wait_all();
    }
    compare(store, id, f.expected);
}

void
edit_import(object_store_t &store, const sha256_t &id, const fixture_t &f, const node_t &leaf,
            const sha256_t &binding, const char *branch, map_policy_t policy)
{
    objstore_test::test_journal_t owner;
    counted_store_t               calls(store);
    CHECK(fork_branch(calls, *owner.journal, id, branch).status == publish_status_t::published);
    CHECK(calls.refs == 1 && calls.writes() == 1);
    const engine_config_t config{.map_policy = policy};
    auto         writer   = session_t::open_branch_write(calls, *owner.journal, branch, config).value();
    auto         expected = f.expected;
    const size_t pos      = 137 * f.page_size + 9;
    expected[pos] ^= byte{1};
    CHECK(writer->set_eoa(expected.size()) && writer->write(pos, std::span(expected).subspan(pos, 1)));
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    CHECK(calls.ranges.size() == 1 && calls.ranges[0].offset == leaf.slots[137].byte_offset);
    CHECK(calls.ranges[0].source.key == side_key && calls.ranges[0].length == f.page_size);
    CHECK(calls.packs == 1 && calls.pack_sizes[0] == k_pack_header_bytes + f.page_size + 4);
    const auto child = read_commit(store, format_hex64(result.commit_id)).value();
    CHECK(child.parent_id == id && child.height == 1 && (1u << child.page_log2) == f.page_size);
    CHECK(child.onion_v1 && onion_binding_id(*child.onion_v1).value() == binding);
    const auto after = read_node(store, format_hex64(child.root_node_id)).value();
    CHECK(after.slots[137].kind == slot_kind_t::page);
    for (size_t i = 0; i < 256; ++i)
        if (i != 137)
            CHECK(after.slots[i].kind == slot_kind_t::external_page && after.slots[i].object_id == binding &&
                  after.slots[i].byte_offset == leaf.slots[i].byte_offset);
    compare(store, result.commit_id, expected);
    compare(store, id, f.expected);
}

void
m6(object_store_t &store, const sha256_t &id, const fixture_t &f, bool scattered, onion_import_spec_t s)
{
    const auto c = read_commit(store, format_hex64(id)).value();
    CHECK(c.page_log2 == 12 && c.height == 1 && c.eof == 1048576);
    const auto leaf    = read_node(store, format_hex64(c.root_node_id)).value();
    const auto binding = onion_binding_id(c.onion_v1.value()).value();
    for (size_t i = 0; i < 256; ++i) {
        const auto &slot = leaf.slots[i];
        CHECK(slot.kind == slot_kind_t::external_page && slot.object_id == binding);
        if (i)
            CHECK((slot.byte_offset == leaf.slots[i - 1].byte_offset + 4096) == !scattered);
    }
    s.map_policy = map_policy_t::hybrid;
    counted_store_t traffic(store);
    const auto      hybrid = import_onion(traffic, s).value();
    CHECK(traffic.nodes == 1 && traffic.commits == 1 && traffic.puts.size() == 2);
    CHECK(!traffic.packs && !traffic.refs && !traffic.ref_reads && !traffic.ranges.empty());
    for (const auto &r : traffic.ranges)
        CHECK(r.source.key == side_key && (r.offset + r.length <= 40 || r.offset >= 4096 + 1048576));
    const auto mapped = read_commit(store, format_hex64(hybrid)).value();
    const auto root   = read_node_with_extents(store, format_hex64(mapped.root_node_id), 12).value();
    CHECK(mapped.page_log2 == 12 && mapped.eof == f.expected.size());
    if (scattered) {
        CHECK(mapped.height == 1 && root.level == 0);
        for (size_t i = 0; i < 256; ++i) {
            const auto &slot = root.slots[i];
            CHECK(slot.kind == slot_kind_t::external_page && slot.object_id == binding);
            CHECK(slot.byte_offset == leaf.slots[i].byte_offset);
        }
    }
    else {
        CHECK(mapped.height == 2 && root.level == 1);
        const auto &extent = root.slots[0];
        CHECK(extent.kind == slot_kind_t::external_extent && extent.object_id == binding);
        CHECK(extent.byte_offset == 4096);
        for (size_t i = 1; i < 256; ++i)
            CHECK(root.slots[i].kind == slot_kind_t::empty);
    }
    compare(store, hybrid, f.expected);

    edit_import(store, id, f, leaf, binding, "edit", map_policy_t::fixed);
    if (!scattered) {
        edit_import(store, hybrid, f, leaf, binding, "edit-inherited", map_policy_t::fixed);
        edit_import(store, hybrid, f, leaf, binding, "edit-hybrid", map_policy_t::hybrid);
    }
}

// A full leaf of adjacent pages, as in the promotion case, but with 2 KiB pages.
// Check both external and native runs: a partial edit alone breaks contiguity.
void
small_pages()
{
    constexpr size_t page = 2048, length = 256 * page;
    fixture_t        f{page, {}, bytes_t(page), bytes_t(length)};
    wire::revision_t revision{length, {}};
    for (size_t pos = 0; pos < length; pos += page) {
        revision.entries.emplace_back(pos, page + pos);
        std::fill_n(f.expected.begin() + pos, page, byte(pos / page));
    }
    f.sidecar.insert(f.sidecar.end(), f.expected.begin(), f.expected.end());
    wire::finish(f.sidecar, page, 0, {revision}, 2);
    pin("adjacent-2k.onion", f.sidecar);
    pin("adjacent-2k.r1", f.expected);

    store_t fixture;
    auto   &store = *fixture.local;
    auto    s     = fixture.install(f);
    s.map_policy  = map_policy_t::hybrid;
    const auto id = import_onion(store, s).value();
    const auto c  = read_commit(store, format_hex64(id)).value();
    CHECK(c.page_log2 == 11 && c.height == 1 && c.eof == length);
    const auto binding = onion_binding_id(c.onion_v1.value()).value();
    const auto leaf    = read_node(store, format_hex64(c.root_node_id)).value();
    for (size_t i = 0; i < leaf.slots.size(); ++i) {
        const auto &slot = leaf.slots[i];
        CHECK(slot.kind == slot_kind_t::external_page && slot.object_id == binding);
        CHECK(slot.byte_offset == (i + 1) * page);
    }
    compare(store, id, f.expected);
    edit_import(store, id, f, leaf, binding, "small", s.map_policy);

    test_journal_t        owner;
    const engine_config_t config{.map_policy = s.map_policy};
    auto writer = session_t::open_branch_write(store, *owner.journal, "small", config).value();
    auto fresh  = f.expected;
    for (auto &b : fresh)
        b ^= byte{0xa5};
    CHECK(writer->set_eoa(length) && writer->write(0, fresh));
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    const auto child = read_commit(store, format_hex64(result.commit_id)).value();
    CHECK(child.page_log2 == 11 && child.height == 1 && child.onion_v1);
    const auto native = read_node(store, format_hex64(child.root_node_id)).value();
    for (size_t i = 0; i < native.slots.size(); ++i) {
        const auto &slot = native.slots[i];
        CHECK(slot.kind == slot_kind_t::page && slot.object_id == native.slots[0].object_id);
        CHECK(slot.byte_offset == k_pack_header_bytes + i * page);
    }
    compare(store, result.commit_id, fresh);
    compare(store, id, f.expected);
}

void
verified_scratch()
{
    store_t    store;
    const auto f = make_hdf5(layout_t::scratch);
    auto       s = store.install(f);
    CHECK(!s.base && fs::remove(store.path));
    s.sidecar.sha256 = sha256(f.sidecar).value();
    s.verify         = base_verify_t::on;
    constexpr engine_config_t verified{.base_verify = base_verify_t::on};
    const auto                id = import_onion(*store.local, s).value();
    compare(*store.local, id, f.expected, verified);

    // Change the first payload byte without touching the wire checksums.
    std::fstream side(store.dir.external_root() / side_key, std::ios::binary | std::ios::in | std::ios::out);
    CHECK(side.seekp(61).put(static_cast<char>(f.sidecar[61] ^ byte{1})).flush());
    counted_store_t calls(*store.local);
    const auto      imported = import_onion(calls, s);
    CHECK(!imported && std::get<objstore::error_t>(imported.error().cause).code == errc_t::corrupt);
    CHECK(calls.puts.empty() && !calls.writes());
    bool       emitted  = false;
    const auto exported = export_commit(calls, id, verified, [&](auto) -> result_t<void> {
        emitted = true;
        return {};
    });
    CHECK(!exported && exported.error().code == errc_t::corrupt && !emitted);
}

void
hdf5_images()
{
    using enum layout_t;
    bytes_t adjacent_image;
    for (auto [layout, name] : std::array{std::pair{scratch, "scratch"}, std::pair{unaligned, "unaligned"},
                                          std::pair{shortened, "shortened"}, std::pair{adjacent, "adjacent"},
                                          std::pair{scattered, "scattered"}}) {
        const auto f = make_hdf5(layout);
        if (!f.base.empty())
            pin(std::string(name) + ".base", f.base);
        pin(std::string(name) + ".onion", f.sidecar);
        pin(std::string(name) + ".r1", f.expected);
        store_t store;
        auto    s = store.install(f);
        if (f.base.empty()) {
            std::ifstream marker(store.path, std::ios::binary);
            std::string   text;
            CHECK(std::getline(marker, text) && text == "ONIONEOF");
            CHECK(fs::remove(store.path)); // Not even a stat of the marker may be required.
        }
        else {
            s.public_revision = 0;
            compare(*store.local, import_onion(*store.local, s).value(), f.base);
            s.public_revision = 1;
        }
        counted_store_t calls(*store.local);
        const auto      id = import_onion(calls, s).value();
        CHECK(!calls.packs && !calls.refs && !calls.ref_reads && calls.commits == 1);
        for (const auto &r : calls.ranges) {
            CHECK(r.source.key == side_key);
            if (f.page_size == 4096)
                CHECK(r.offset + r.length <= 40 || r.offset >= 4096 + 1048576);
        }
        const auto c = read_commit(*store.local, format_hex64(id)).value();
        CHECK(c.base.has_value() == !f.base.empty() &&
              c.base_limit == std::min(f.base.size(), f.expected.size()));
        compare(*store.local, id, f.expected);
        if (layout == adjacent || layout == scattered) {
            if (layout == adjacent)
                adjacent_image = f.expected;
            else
                CHECK(adjacent_image == f.expected);
            m6(*store.local, id, f, layout == scattered, s);
        }
        else
            growth(store, id, f);
        // Compare complete source objects, including unreferenced and hidden bytes.
        auto unchanged = [&](const char *key, const bytes_t &original) {
            bytes_t bytes(original.size());
            CHECK(store.local->stat_external({key, {}}).value().size == original.size());
            CHECK(store.local->get_external_range({key, {}}, 0, bytes) && bytes == original);
        };
        unchanged(side_key, f.sidecar);
        if (!f.base.empty())
            unchanged(base_key, f.base);
    }
}
} // namespace

int
main(int argc, char **argv)
{
    return run_test_main([&] {
        pairing();
        omissions();
        mutations();
        streaming();
        wide();
        verified_scratch();
        hdf5_images();
        small_pages();
        if (argc == 2 && std::string_view(argv[1]) == "--manifest") {
            std::cout << manifest.str();
            return;
        }
        CHECK(argc == 1);
        std::ifstream expected(ONION_MANIFEST);
        CHECK(expected);
        std::string        line;
        std::istringstream actual(manifest.str());
        while (std::getline(actual, line)) {
            std::string pinned;
            if (!std::getline(expected, pinned) || pinned != line) {
                std::cerr << "Expected: " << pinned << "\nActual: " << line << '\n';
                CHECK(false);
            }
        }
        CHECK(expected.peek() == std::char_traits<char>::eof());
    });
}
