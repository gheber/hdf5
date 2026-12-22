#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <vector>

#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

constexpr std::size_t page = 4096, span_bytes = 256 * page;
using bytes_t = std::vector<std::byte>;

// Keep real, nonzero base bytes under the first pages. Neither an unrecognized
// mapping nor a failed source read may expose them.
struct fixture_t : base_fixture_t {
    commit_t snapshot = read_commit(*store, format_hex64(genesis)).value();
    node_t   root;
    bytes_t  expected = bytes_t(span_bytes);

    fixture_t()
    {
        root.level   = 1;
        snapshot.eof = span_bytes;
        for (std::size_t i = 0; i < expected.size(); ++i)
            expected[i] = static_cast<std::byte>((i / page + 17 * (i % page) + 3) & 255);
    }

    sha256_t
    save()
    {
        snapshot.op_id        = mint_id128().value();
        snapshot.height       = root.level + 1;
        snapshot.root_node_id = write_node(*store, root).value().id;
        return write_commit(*store, snapshot).value().id;
    }

    void
    check_span(const sha256_t &pin)
    {
        auto reader = session_t::open_commit(*store, pin, {.base_verify = base_verify_t::on}).value();
        CHECK(reader->set_eoa(span_bytes));
        check_bytes(*reader, 0, std::span(expected).first(page));
        check_bytes(*reader, 137 * page - 5, std::span(expected).subspan(137 * page - 5, 17));
        check_bytes(*reader, span_bytes - page, std::span(expected).last(page));
        bytes_t out;
        CHECK(export_bytes(*store, pin, out) && out == expected);
    }

    void
    failure(const sha256_t &pin, errc_t code, std::uint64_t addr = 0, engine_config_t config = {})
    {
        auto reader = session_t::open_commit(*store, pin, config).value();
        CHECK(reader->set_eoa(reader->eof()));
        bytes_t out(2, std::byte{0xbc});
        check_error(reader->read(addr, out), code);
        CHECK(out == bytes_t(2, std::byte{0xbc}));
        bool sent = false;
        check_error(export_commit(*store, pin, config,
                                  [&](auto) -> result_t<void> {
                                      sent = true;
                                      return {};
                                  }),
                    code);
        CHECK(!sent);
    }
};

void
flip(const std::filesystem::path &path, std::size_t offset)
{
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    char         byte;
    CHECK(file.seekg(offset).get(byte));
    CHECK(file.seekp(offset).put(byte ^ 1));
    file.close();
    CHECK(file);
}

void
check_writer(fixture_t &f, const sha256_t &pin)
{
    test_journal_t owner;
    auto          &store = *f.store;
    CHECK(create_ref(store, "edit", pin).outcome == cas_outcome_t::ok);
    const engine_config_t hybrid{.map_policy = map_policy_t::hybrid};
    CHECK(create_ref(store, "replace", pin).outcome == cas_outcome_t::ok);
    // Compare complete stored objects, including pack headers and checksum tables.
    // A pinned reader alone could return cached bytes or miss an unused slice.
    const auto &source     = f.root.slots[0];
    auto        node_bytes = [&](const sha256_t &id) {
        return store.get_immutable(immutable_kind_t::node, format_hex64(id), k_max_node_bytes).value();
    };
    auto pack_bytes = [&](const sha256_t &id) {
        return store.get_immutable(immutable_kind_t::pack, format_hex64(id), k_max_pack_bytes).value();
    };
    auto source_bytes = [&] {
        if (source.kind == slot_kind_t::native_extent)
            return pack_bytes(source.object_id);
        const auto          &binding = f.snapshot.onion_v1.value();
        const external_ref_t sidecar{binding.key, binding.version};
        bytes_t              bytes(store.stat_external(sidecar).value().size);
        CHECK(store.get_external_range(sidecar, 0, bytes));
        return bytes;
    };
    const auto old_root = node_bytes(f.snapshot.root_node_id);
    const auto old_data = source_bytes();
    auto       original = session_t::open_commit(store, pin, {}).value();
    CHECK(original->set_eoa(span_bytes));
    auto edit = session_t::open_branch_write(store, *owner.journal, "replace", hybrid).value();
    CHECK(edit->set_eoa(span_bytes));
    CHECK(edit->write(42 * page, bytes_t(page, std::byte{0xc5})));
    const auto second = edit->publish();
    CHECK(second.status == publish_status_t::published && edit->stats().packs_uploaded == 1);
    CHECK(node_bytes(f.snapshot.root_node_id) == old_root);
    CHECK(source_bytes() == old_data);
    const auto demoted = read_commit(store, format_hex64(second.commit_id)).value();
    CHECK(demoted.height == 1 && demoted.parent_id == pin);
    const auto old_leaf = node_bytes(demoted.root_node_id);
    const auto leaf     = read_node(store, format_hex64(demoted.root_node_id)).value();
    CHECK(leaf.slots[42].kind == slot_kind_t::page && leaf.slots[42].object_id != source.object_id);
    const auto edit_pack = pack_bytes(leaf.slots[42].object_id);
    auto       changed   = f.expected;
    std::fill_n(changed.begin() + 42 * page, page, std::byte{0xc5});
    auto middle = session_t::open_commit(store, second.commit_id, {}).value();
    CHECK(middle->set_eoa(span_bytes));

    auto replace = session_t::open_branch_write(store, *owner.journal, "replace", hybrid).value();
    auto fresh   = f.expected;
    for (auto &byte : fresh)
        byte ^= std::byte{0x73};
    CHECK(replace->set_eoa(span_bytes));
    CHECK(replace->write(0, std::span(fresh).first(page + 13)));
    CHECK(replace->write(page + 13, std::span(fresh).subspan(page + 13)));
    const auto third = replace->publish();
    CHECK(third.status == publish_status_t::published);
    CHECK(node_bytes(f.snapshot.root_node_id) == old_root);
    CHECK(source_bytes() == old_data);
    CHECK(node_bytes(demoted.root_node_id) == old_leaf);
    CHECK(pack_bytes(leaf.slots[42].object_id) == edit_pack);
    check_bytes(*original, 0, f.expected);
    check_bytes(*middle, 0, changed);
    bytes_t image;
    CHECK(export_bytes(store, second.commit_id, image) && image == changed);
    image.clear();
    CHECK(export_bytes(store, third.commit_id, image) && image == fresh);
    const auto promoted = read_commit(store, format_hex64(third.commit_id)).value();
    CHECK(promoted.height == 2 && promoted.parent_id == second.commit_id);
    const auto root = read_node_with_extents(store, format_hex64(promoted.root_node_id), 12).value();
    CHECK(root.slots[0].kind == slot_kind_t::native_extent && root.slots[0].byte_offset == 64);
    const auto kind =
        source.kind == slot_kind_t::native_extent ? slot_kind_t::page : slot_kind_t::external_page;
    for (std::size_t i = 0; i < leaf.slots.size(); ++i) {
        const auto &slot = leaf.slots[i];
        if (i == 42)
            CHECK(slot.byte_offset == 64);
        else {
            CHECK(slot.kind == kind && slot.object_id == source.object_id);
            CHECK(slot.byte_offset == source.byte_offset + i * page);
        }
    }

    // Even a fixed writer must trim an inherited extent. Regrow after reopening
    // so neither a temporary mask nor EOF can hide a leaked base or old suffix.
    for (const auto limit : {page, page + 17}) {
        const auto branch = limit == page ? "aligned" : "partial";
        CHECK(create_ref(store, branch, pin).outcome == cas_outcome_t::ok);
        auto shrink = session_t::open_branch_write(store, *owner.journal, branch, {}).value();
        CHECK(shrink->set_eoa(limit) && shrink->truncate());
        const auto trimmed = shrink->publish();
        CHECK(trimmed.status == publish_status_t::published);
        const auto c = read_commit(store, format_hex64(trimmed.commit_id)).value();
        CHECK(c.height == 1 && c.base_limit == limit && c.eof == limit);
        const auto prefix = read_node(store, format_hex64(c.root_node_id)).value();
        CHECK(prefix.slots[0].kind == kind && prefix.slots[0].object_id == source.object_id);
        for (std::size_t i = (limit + page - 1) / page; i < prefix.slots.size(); ++i)
            CHECK(prefix.slots[i].kind == slot_kind_t::empty);
        auto grow = session_t::open_branch_write(store, *owner.journal, branch, hybrid).value();
        CHECK(grow->set_eoa(span_bytes) && grow->truncate());
        const auto again = grow->publish();
        CHECK(again.status == publish_status_t::published);
        auto masked = f.expected;
        std::fill(masked.begin() + limit, masked.end(), std::byte{});
        image.clear();
        CHECK(export_bytes(store, again.commit_id, image) && image == masked);
        CHECK(read_commit(store, format_hex64(again.commit_id))->base_limit == limit);
    }

    // Grow a sibling leaf, then remove it. The only surviving slot is an extent,
    // not a child to collapse into a height-one root.
    auto writer = session_t::open_branch_write(store, *owner.journal, "edit", {}).value();
    CHECK(writer->set_eoa(span_bytes + page));
    CHECK(writer->write(span_bytes, bytes_t(page, std::byte{0xe2})));
    const auto grown = writer->publish();
    CHECK(grown.status == publish_status_t::published);
    bytes_t out;
    CHECK(export_bytes(store, grown.commit_id, out));
    auto expected = f.expected;
    expected.resize(span_bytes + page, std::byte{0xe2});
    CHECK(out == expected);
    writer = session_t::open_branch_write(store, *owner.journal, "edit", {}).value();
    CHECK(writer->set_eoa(span_bytes) && writer->truncate());
    const auto cut = writer->publish();
    CHECK(cut.status == publish_status_t::published);
    const auto c = read_commit(store, format_hex64(cut.commit_id)).value();
    CHECK(c.height == 2 && c.root_node_id == f.snapshot.root_node_id);
    f.check_span(cut.commit_id);
    f.check_span(pin);
}

void
native()
{
    fixture_t  f;
    const auto pack = write_pack(*f.store, 12, f.expected).value();
    auto      &slot = f.root.slots[0];
    slot            = {slot_kind_t::native_extent, pack.id, 64};
    const auto pin  = f.save();
    CHECK(!read_node(*f.store, format_hex64(f.snapshot.root_node_id)));
    check_writer(f, pin);

    // Page zero fits but the last page is outside the declared payload.
    slot.byte_offset += page;
    const auto shifted = f.save();
    f.failure(shifted, errc_t::corrupt);

    // An aligned trim never reads the boundary page. Demotion must not turn
    // this invalid extent into a valid reference to page one of the pack.
    test_journal_t owner;
    CHECK(create_ref(*f.store, "shifted", shifted).outcome == cas_outcome_t::ok);
    const auto before = read_ref(*f.store, "shifted").value();
    auto       writer = session_t::open_branch_write(*f.store, *owner.journal, "shifted", {}).value();
    CHECK(writer->set_eoa(page) && writer->truncate());
    const auto trim = writer->publish();
    CHECK(trim.status == publish_status_t::refused && trim.error.code == errc_t::corrupt);
    check_ref(*f.store, "shifted", before);

    slot.byte_offset     = 64;
    f.snapshot.page_log2 = 5;
    f.failure(f.save(), errc_t::corrupt);
    const auto path = f.dir.lineage_root() / "packs" / pack.id_hex;
    flip(path, 64 + 255 * page + 77);
    auto reader = session_t::open_commit(*f.store, pin, {}).value();
    CHECK(reader->set_eoa(span_bytes));
    check_bytes(*reader, 0, std::span(f.expected).first(page));
    // The request ends before the flipped byte, but touches the damaged page.
    f.failure(pin, errc_t::corrupt, 255 * page - 1);
    std::filesystem::resize_file(path, pack.encoded_size - 1);
    f.failure(pin, errc_t::short_object);
}

void
sidecar()
{
    fixture_t  f;
    const auto path = f.dir.external_root() / "sidecar";
    bytes_t    data(53, std::byte{0x5a}); // No native alignment requirement.
    data.insert(data.end(), f.expected.begin(), f.expected.end());
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(data.data()), data.size());
    file.close();
    CHECK(file);
    f.snapshot.onion_v1            = commit_base_binding_t{"sidecar", {}, data.size(), sha256(data).value()};
    f.snapshot.external_pack_count = 1;
    auto &slot                     = f.root.slots[0];
    slot           = {slot_kind_t::external_extent, onion_binding_id(*f.snapshot.onion_v1).value(), 53};
    const auto pin = f.save();
    check_writer(f, pin);

    ++slot.byte_offset; // Only the last byte exceeds the pin.
    f.failure(f.save(), errc_t::corrupt);
    --slot.byte_offset;
    slot.object_id[0] ^= 1;
    f.failure(f.save(), errc_t::corrupt);
    slot.object_id[0] ^= 1;
    f.snapshot.onion_v1.reset();
    f.snapshot.external_pack_count = 0;
    f.failure(f.save(), errc_t::corrupt);
    flip(path, data.size() - 1);
    f.failure(pin, errc_t::corrupt, 0, {.base_verify = base_verify_t::on});
    std::filesystem::resize_file(path, data.size() - 1);
    f.failure(pin, errc_t::short_object);
}

void
mixed_versions()
{
    fixture_t f;
    bytes_t   payload(page, std::byte{0x94});
    payload.insert(payload.end(), f.expected.begin(), f.expected.end());
    const auto pack = write_pack(*f.store, 12, payload).value();
    node_t     leaf;
    leaf.slots[255] = {slot_kind_t::page, pack.id, 64};
    node_t middle;
    middle.level         = 1;
    middle.slots[0]      = {slot_kind_t::child, write_node(*f.store, leaf).value().id, 0};
    middle.slots[1]      = {slot_kind_t::native_extent, pack.id, 64 + page};
    f.root.level         = 2;
    f.root.slots[1]      = {slot_kind_t::child, write_node(*f.store, middle).value().id, 0};
    constexpr auto start = 65536 * page + span_bytes;
    f.snapshot.eof       = start + span_bytes;
    auto reader          = session_t::open_commit(*f.store, f.save(), {.node_cache_max = 1}).value();
    CHECK(reader->set_eoa(f.snapshot.eof));
    check_bytes(*reader, start - page, payload);
    check_bytes(*reader, start - 2 * page, bytes_t(page));
}

} // namespace

int
main()
{
    return run_test_main([] {
        native();
        sidecar();
        mixed_versions();
    });
}
