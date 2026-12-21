#include <algorithm>
#include <array>
#include <bitset>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <type_traits>
#include <vector>

#include "test_journal.hpp"
#include "counted_store.hpp"
#include "objstore/local_store.hpp"
#include "objstore/onion.hpp"
#include "radix.hpp"
#include "store_test_process.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

using bytes_t               = std::vector<std::byte>;
namespace fs                = std::filesystem;
constexpr auto canonical    = "tst_onion_objs.h5";
constexpr auto onion        = "tst_onion_objs.h5.onion";
constexpr auto sidecar_hash = "c9ca24b7fe57639d32667f4f465e976028b79246b4759ea60ef2e10877a0a957";
// Independently overlay the fixture's fixed record offsets on a zero-extended
// canonical image, clipping the final 32-byte slice to 24 bytes. Not a stock oracle.
constexpr std::array      hashes{"fbdf0486bd68aceeddd29356a5efde8dd5ad6c3c6316521ee04404afeb770c4d",
                            "a455fc85f4ac6065bcca9f92169de59258b06e2d17bdc0a065160ef85ce813bb",
                            "1c668bba044212d39e7b2aaeb05cb27db68611492e5b1f657422529122519800",
                            "feebe144ad9d0adc9c605059ac97e65800aa885763bb2b43fc1663b1713d146b",
                            "e448b17a920eaaaae1cfcf4b679628cec1395ad91ccc2f77229a8abf3817813e",
                            "45db46267d34d574626629570ac9a17dbaa1133647a97992e879917c3cf9609d",
                            "f73b8dbe1be450faa9d823f9ef729a6bb03fb91abe91987921e14c3e376c200e"};
constexpr engine_config_t verified{.base_verify = base_verify_t::on};

onion_import_spec_t
spec(std::uint64_t revision = 6)
{
    return {{onion, {}, 24995, parse_hex64(sidecar_hash).value()},
            commit_base_binding_t{canonical, {}, 6064, parse_hex64(hashes[0]).value()},
            revision,
            "label"};
}

struct fixture_t {
    scratch_dir_t                  dir{"onion_import"};
    std::unique_ptr<local_store_t> store =
        local_store_t::open({dir.lineage_root(), dir.external_root()}).value();

    fixture_t()
    {
        restore(canonical);
        restore(onion);
    }
    fs::path
    path(const char *key) const
    {
        return dir.external_root() / key;
    }
    void
    restore(const char *key) const
    {
        CHECK(fs::copy_file(fs::path(ONION_FIXTURE_DIR) / key, path(key),
                            fs::copy_options::overwrite_existing));
    }
    void
    change(const char *key, std::streamoff offset) const
    {
        std::fstream file(path(key), std::ios::in | std::ios::out | std::ios::binary);
        CHECK(file.seekp(offset).put(0x55).flush());
    }
};

bytes_t
image(object_store_t &store, const sha256_t &id, const engine_config_t &config = {})
{
    bytes_t bytes;
    CHECK(export_commit(store, id, config, [&](std::span<const std::byte> part) -> result_t<void> {
        bytes.insert(bytes.end(), part.begin(), part.end());
        return {};
    }));
    return bytes;
}

struct import_store_t : counted_store_t {
    using counted_store_t::counted_store_t;
    store_capabilities_t
    capabilities() const noexcept override
    {
        auto caps          = counted_store_t::capabilities();
        caps.writable_refs = false;
        return caps;
    }
};

void
trusted_imports(map_policy_t policy)
{
    fixture_t          f;
    std::bitset<24995> allowed;
    auto               allow = [&](unsigned start, unsigned length) {
        for (unsigned i = 0; i < length; ++i)
            allowed.set(start + i);
    };
    allow(0, 40);
    allow(24855, 140);
    for (auto start : {4125, 7908, 10879, 13762, 18329, 22212})
        allow(start, start < 10879 ? 2623 : 2643);
    CHECK(allowed.count() == 15998);
    constexpr std::array parents{"none", "0", "0", "1", "2", "3", "4"};
    for (unsigned n = 0; n <= 6; ++n) {
        import_store_t calls(*f.store);
        auto           s = spec(n);
        s.map_policy     = policy;
        const auto id    = import_onion(calls, s).value();
        CHECK(calls.ref_reads == 0 && calls.refs == 0 && calls.packs == 0);
        CHECK(calls.reads == calls.external_reads && calls.nodes == (n ? 3u : 0u) && calls.commits == 1);
        CHECK(calls.puts.back().kind == immutable_kind_t::commit && calls.puts.back().id == format_hex64(id));
        std::bitset<24995> seen;
        for (const auto &[source, offset, length] : calls.ranges) {
            CHECK(source.key == onion && source.version.empty() && length > 0);
            for (std::size_t i = 0; i < length; ++i) {
                CHECK(!seen.test(offset + i));
                seen.set(offset + i);
            }
        }
        CHECK(seen == allowed);
        const auto c = read_commit(*f.store, format_hex64(id)).value();
        CHECK(!c.parent_id && c.branch == "label" && c.page_log2 == 5 && c.height == (n ? 2 : 0));
        if (n) {
            const auto root = read_node(*f.store, format_hex64(c.root_node_id)).value();
            for (unsigned i : {0, 1}) {
                CHECK(root.slots[i].kind == slot_kind_t::child);
                const auto leaf = read_node(*f.store, format_hex64(root.slots[i].object_id)).value();
                CHECK(leaf.level == 0);
                for (const auto &slot : leaf.slots)
                    CHECK(slot.kind == slot_kind_t::empty || slot.kind == slot_kind_t::external_page);
            }
        }
        CHECK(c.base_limit == 6064 && c.eof == (n ? 9016 : 6064));
        CHECK(c.base && c.base->sha256 == spec().base->sha256 && c.onion_v1 &&
              c.onion_v1->sha256 == spec().sidecar.sha256);
        CHECK(c.provenance ==
              "onion-v1;public=" + std::to_string(n) + ";raw-parent=" + parents[n] + ";pair=canonical");
        counted_store_t reads(*f.store);
        const auto      bytes = image(reads, id);
        CHECK(bytes.size() == c.eof && sha256_hex(bytes).value() == hashes[n]);
        if (!n)
            CHECK(std::ranges::all_of(reads.ranges, [](const auto &r) { return r.source.key == canonical; }));
        else {
            CHECK(!reads.ranges.empty() && reads.ranges.back().offset == 125 &&
                  reads.ranges.back().length == 24);
            CHECK(reads.ranges.back().source.key == onion);
        }
    }
}

void
rejections()
{
    fixture_t      f;
    import_store_t calls(*f.store);
    auto           reject = [&](const onion_import_spec_t &s, auto reason) {
        const auto result = import_onion(calls, s);
        CHECK(!result && !calls.writes() && !calls.ref_reads);
        if constexpr (std::is_same_v<decltype(reason), errc_t>)
            CHECK(std::get<objstore::error_t>(result.error().cause).code == reason);
        else
            CHECK(std::get<onion_rejection_t>(result.error().cause) == reason);
        return result.error().where;
    };
    auto s       = spec();
    s.map_policy = static_cast<map_policy_t>(255);
    reject(s, errc_t::invalid_argument);
    CHECK(!calls.reads);
    s = spec();
    s.base.reset();
    reject(s, onion_rejection_t::inconsistent);
    reject(spec(7), onion_rejection_t::inconsistent);
    for (unsigned size : {8, 6063, 6065}) {
        s            = spec();
        s.base->size = size;
        reject(s, onion_rejection_t::inconsistent);
        fs::resize_file(f.path(canonical), size);
        reject(spec(), onion_rejection_t::inconsistent);
        f.restore(canonical);
    }
    s        = spec();
    s.branch = ".hidden";
    reject(s, errc_t::invalid_argument);
    s                 = spec();
    s.sidecar.version = "unavailable";
    reject(s, errc_t::unsupported);
    s           = spec();
    s.base->key = "../outside";
    reject(s, errc_t::invalid_argument);
    s = spec();
    ++s.sidecar.size;
    reject(s, errc_t::short_object);
    s = spec();
    s.base->sha256.reset();
    reject(s, errc_t::invalid_argument);
    s.sidecar.sha256.reset();
    s.verify = base_verify_t::on;
    reject(s, errc_t::invalid_argument);
    s.verify      = base_verify_t::off;
    const auto id = import_onion(*f.store, s).value();
    CHECK(!session_t::open_commit(*f.store, id, verified));
    CHECK(!export_commit(*f.store, id, verified, [](auto) -> result_t<void> {
        CHECK(false);
        return {};
    }));
    f.change(onion, 22212 + 8);
    const auto location = reject(spec(0), onion_rejection_t::malformed);
    CHECK(location.slot == 5 && location.offset == 24851);
    f.restore(onion);
    for (bool base : {false, true}) {
        s        = spec(0);
        s.verify = base_verify_t::on;
        (base ? *s.base->sha256 : *s.sidecar.sha256)[0] ^= 1;
        reject(s, errc_t::corrupt);
        s.public_revision = 6;
        reject(s, errc_t::corrupt);
    }
}

struct bad_receipt_t : import_store_t {
    using import_store_t::import_store_t;
    immutable_kind_t target = immutable_kind_t::node;
    unsigned         field  = 0;
    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> bytes) override
    {
        auto result = import_store_t::put_immutable(kind, id, bytes);
        CHECK(result);
        if (kind == target) {
            CHECK(result->created == (kind == immutable_kind_t::commit));
            if (field == 0)
                result->key += 'x';
            else if (field == 1)
                ++result->size;
            else
                result->sha256[0] ^= 1;
        }
        return result;
    }
};

void
receipts()
{
    fixture_t  f;
    const auto first = import_onion(*f.store, spec()).value();
    CHECK(import_onion(*f.store, spec()).value() != first);
    for (auto target : {immutable_kind_t::node, immutable_kind_t::commit}) {
        bad_receipt_t calls(*f.store);
        calls.target = target;
        for (calls.field = 0; calls.field < 3; ++calls.field) {
            const auto result = import_onion(calls, spec());
            CHECK(!result && !calls.refs && !calls.ref_reads && !calls.packs);
            if (target == immutable_kind_t::node) {
                const auto &e = std::get<engine_error_t>(result.error().cause);
                CHECK(!calls.commits && e.code == errc_t::corrupt && e.reason == reason_t::upload_failed);
            }
            else
                CHECK(std::get<objstore::error_t>(result.error().cause).code == errc_t::corrupt);
        }
    }
}

void
failed_read(session_t &reader, std::uint64_t address, errc_t code)
{
    bytes_t    out(8, std::byte{0xa5});
    const auto before = out;
    auto       result = reader.read(address, out);
    CHECK(!result && result.error().code == code && out == before);
}

// Disk stands in for two retained versions. Never resolve a request for latest.
struct versioned_t : observed_store_t {
    using observed_store_t::observed_store_t;
    std::string changed;
    store_capabilities_t
    capabilities() const noexcept override
    {
        return {false, false, true};
    }
    external_ref_t
    local(const external_ref_t &ext) const
    {
        CHECK(ext.version == (ext.key == canonical ? "base-id" : "sidecar-id"));
        return {ext.key, {}};
    }
    result_t<object_meta_t>
    stat_external(const external_ref_t &ext) override
    {
        auto meta = observed_store_t::stat_external(local(ext));
        CHECK(meta);
        meta->version = changed == ext.key ? "wrong" : ext.version;
        return meta;
    }
    result_t<void>
    get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out) override
    {
        return observed_store_t::get_external_range(local(ext), offset, out);
    }
};

// Change a payload byte between the verified header and history reads. The
// history itself still passes Fletcher checks, so only a fresh scan detects it.
struct changing_store_t : import_store_t {
    using import_store_t::import_store_t;
    result_t<void>
    get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out) override
    {
        auto read = import_store_t::get_external_range(ext, offset, out);
        if (read && ext.key == onion && ranges.size() > 1 && offset <= 61 && 61 - offset < out.size())
            out[61 - offset] ^= std::byte{1};
        return read;
    }
};

void
verification()
{
    fixture_t f;
    auto      s = spec();
    s.verify    = base_verify_t::on;
    import_store_t scans(*f.store);
    CHECK(import_onion(scans, s));
    CHECK(scans.ranges.size() > 2);
    for (const auto &r : scans.ranges)
        CHECK(!r.offset && r.length == (r.source.key == onion ? 24995u : 6064u));
    changing_store_t changed(*f.store);
    const auto       failure = import_onion(changed, s);
    CHECK(!failure && !changed.writes() && failure.error().where.offset == 24855);
    CHECK(std::get<objstore::error_t>(failure.error().cause).code == errc_t::corrupt);
    versioned_t backend(*f.store);
    s.base->version   = "base-id";
    s.sidecar.version = "sidecar-id";
    import_store_t calls(backend);
    const auto     id = import_onion(calls, s).value();
    CHECK(!calls.ranges.empty() && calls.ranges.front().length == 24995 &&
          calls.ranges.back().length == 6064);
    calls.ranges.clear();
    auto reader = session_t::open_commit(calls, id, verified).value();
    CHECK(reader->set_eoa(reader->eof()) && calls.ranges.empty());
    bytes_t out(3);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(reader->read(800, out) && reader->read(8929, out));
    CHECK(calls.ranges.size() == 4);
    CHECK(calls.ranges[0].length == 6064 && calls.ranges[1].length == 24995);
    CHECK(calls.ranges[2].offset == 800 && calls.ranges[3].offset == 62 && calls.ranges[3].length == 3);
    for (const auto key : {canonical, onion}) {
        backend.changed = key;
        failed_read(*reader, std::string_view(key) == canonical ? 800 : 8929, errc_t::corrupt);
        CHECK(calls.ranges.size() == 4);
        import_store_t wrong(backend);
        CHECK(!import_onion(wrong, s) && !wrong.writes());
    }
}

void
damage()
{
    objstore_test::test_journal_t owner;
    fixture_t                     f;
    const auto                    id     = import_onion(*f.store, spec()).value();
    auto                          reader = session_t::open_commit(*f.store, id, verified).value();
    CHECK(reader->set_eoa(reader->eof()));
    for (const auto key : {canonical, onion}) {
        const bool base = std::string_view(key) == canonical;
        // A successful first piece must not escape if the second source fails.
        const auto address = base ? 796 : 5724;
        bytes_t    out(8);
        CHECK(reader->read(address, out));
        f.change(key, base ? 800 : 21764);
        failed_read(*reader, address, errc_t::corrupt);
        auto trusted = session_t::open_commit(*f.store, id, {}).value();
        CHECK(trusted->set_eoa(trusted->eof()) && trusted->read(address, out));
        CHECK(out[4] == std::byte{0x55}); // Same-size substitution is invisible in trusted mode.
        fs::resize_file(f.path(key), fs::file_size(f.path(key)) - 1);
        failed_read(*trusted, address, errc_t::short_object);
        CHECK(fs::remove(f.path(key)));
        failed_read(*reader, address, errc_t::not_found);
        import_store_t calls(*f.store);
        const auto     result = import_onion(calls, spec());
        CHECK(!result && std::get<objstore::error_t>(result.error().cause).code == errc_t::not_found &&
              !calls.writes());
        f.restore(key);
    }
    CHECK(fork_branch(*f.store, *owner.journal, id, "damage").status == publish_status_t::published);
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, "damage", {}).value();
    CHECK(writer->set_eoa(writer->eof()) && fs::remove(f.path(onion)));
    CHECK(writer->write(0, bytes_t(32))); // No old bytes needed for full overwrite.
    CHECK(!writer->write(33, bytes_t(1)) && writer->sticky_error());
    CHECK(writer->publish().error.reason == reason_t::sticky_error);
    CHECK(read_ref(*f.store, "damage").value().head.tip_commit_id == id);
}

void
binding_checks()
{
    fixture_t          f;
    const auto         geometry = page_geometry_t::make(5).value();
    const auto         binding  = onion_binding_id(spec().sidecar).value();
    const radix_edit_t edit{1, {slot_kind_t::external_page, binding, 61}};
    node_t             node;
    node.slots[1] = edit.slot;
    const radix_root_t root{write_node(*f.store, node).value().id, 1};
    auto               reject = [&](std::optional<radix_binding_t> context) {
        counted_store_t calls(*f.store);
        radix_t         tree(calls, geometry, 1, context);
        const auto      hole = tree.lookup(root, 0); // Another slot in this leaf is invalid.
        CHECK(!hole && hole.error().code == errc_t::corrupt);
        const auto result = tree.rebuild({}, geometry.page_limit(), {&edit, 1});
        CHECK(!result && result.error().code == errc_t::corrupt && !calls.writes());
    };
    reject({});
    reject(radix_binding_t{{1}, 24995});
    reject(radix_binding_t{binding, 92});
    radix_t exact(*f.store, geometry, 1, radix_binding_t{binding, 93});
    CHECK(exact.lookup(root, 1).value()->byte_offset == 61);
}

void
check_session(session_t &session, const bytes_t &expected)
{
    bytes_t bytes(expected.size(), std::byte{0xa5});
    CHECK(session.eof() == expected.size() && session.read(0, bytes) && bytes == expected);
}

void
restart(object_store_t &store, const sha256_t &parent, const sha256_t &child)
{
    objstore_test::test_journal_t owner;
    auto                          expected = image(store, parent, verified);
    CHECK(sha256_hex(expected).value() == hashes[6]);
    expected[1] = std::byte{0x35};
    expected.resize(865);
    expected.resize(9016);
    auto reader = session_t::open_branch_read(store, "edit", verified).value();
    CHECK(reader->pinned_commit() == child && reader->base_limit() == 865 && reader->set_eoa(9016));
    check_session(*reader, expected);
    CHECK(image(store, child) == expected);
    const auto c = read_commit(store, format_hex64(child)).value();
    CHECK(c.parent_id == parent && c.branch == "edit" && c.height == 1 && c.onion_v1);
    CHECK(c.provenance == read_commit(store, format_hex64(parent)).value().provenance);
    const auto leaf = read_node(store, format_hex64(c.root_node_id)).value();
    CHECK(leaf.slots[0].kind == slot_kind_t::page && leaf.slots[1].kind == slot_kind_t::external_page);
    auto writer = session_t::open_branch_write(store, *owner.journal, "edit", {}).value();
    CHECK(writer->set_eoa(9016) && writer->write(0, bytes_t(800)));
    const auto last = writer->publish();
    CHECK(last.status == publish_status_t::published);
    const auto final = read_commit(store, format_hex64(last.commit_id)).value();
    CHECK(final.onion_v1 && final.parent_id == child && final.provenance == c.provenance);
    const auto raw =
        store.get_immutable(immutable_kind_t::node, format_hex64(final.root_node_id), k_max_node_bytes)
            .value();
    CHECK(raw[8] == std::byte{1}); // The last external slot was replaced.
    std::fill_n(expected.begin(), 800, std::byte{});
    CHECK(image(store, last.commit_id) == expected);
}

void
fork_edits(char *exe)
{
    objstore_test::test_journal_t owner;
    fixture_t                     f;
    const auto                    id       = import_onion(*f.store, spec()).value();
    auto                          original = image(*f.store, id);
    counted_store_t               calls(*f.store);
    CHECK(fork_branch(calls, *owner.journal, id, "edit").status == publish_status_t::published);
    CHECK(calls.writes() == 1 && calls.refs == 1 && !calls.external_reads);
    auto pin    = session_t::open_branch_read(calls, "edit", {}).value();
    auto writer = session_t::open_branch_write(calls, *owner.journal, "edit", {}).value();
    CHECK(writer->set_eoa(9016) && pin->set_eoa(9016));
    auto expected = original;
    expected[1]   = std::byte{0x35};
    CHECK(writer->write(1, std::span(expected).subspan(1, 1)) && writer->flush());
    CHECK(calls.packs == 1 && !calls.nodes && !calls.commits && calls.refs == 1);
    check_session(*writer, expected);
    for (unsigned end : {8965, 9016, 865, 9016}) {
        CHECK(writer->set_eoa(end) && writer->truncate());
        expected.resize(end);
        check_session(*writer, expected);
    }
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published && calls.refs == 2);
    CHECK(pin->pinned_commit() == id);
    check_session(*pin, original);
    writer.reset();
    pin.reset();
    f.store.reset();
    auto       lineage = f.dir.lineage_root().string(), external = f.dir.external_root().string();
    auto       parent = format_hex64(id), child = format_hex64(result.commit_id);
    char      *args[]{exe, lineage.data(), external.data(), parent.data(), child.data(), nullptr};
    children_t children;
    children.start([&] {
        ::execv(exe, args);
        throw std::system_error(errno, std::generic_category(), "execv");
    });
    children.wait_all();
}

void
hidden_slack()
{
    objstore_test::test_journal_t owner;
    fixture_t                     f;
    f.change(onion, 149); // First invisible byte of the last slice (125 + 24).
    auto s = spec();
    s.sidecar.sha256.reset();
    s.base->sha256.reset();
    const auto id = import_onion(*f.store, s).value();
    for (unsigned start : {9019, 9056, 0}) {
        auto expected = image(*f.store, id);
        CHECK(sha256_hex(expected).value() == hashes[6]);
        const auto name = "grow" + std::to_string(start);
        CHECK(fork_branch(*f.store, *owner.journal, id, name).status == publish_status_t::published);
        auto writer = session_t::open_branch_write(*f.store, *owner.journal, name, {}).value();
        expected.resize(start ? start + 1 : 9057);
        CHECK(writer->set_eoa(expected.size()));
        if (start) {
            expected[start] = std::byte{1};
            CHECK(writer->write(start, std::span(expected).last(1)));
        }
        else
            CHECK(writer->truncate());
        check_session(*writer, expected);
        const auto result = writer->publish();
        CHECK(result.status == publish_status_t::published && image(*f.store, result.commit_id) == expected);
    }
}

} // namespace

int
main(int argc, char **argv)
{
    return run_test_main([&] {
        if (argc == 5) {
            auto store = local_store_t::open({argv[1], argv[2], false}).value();
            restart(*store, parse_hex64(argv[3]).value(), parse_hex64(argv[4]).value());
            return;
        }
        CHECK(argc == 1);
        trusted_imports(map_policy_t::fixed);
        trusted_imports(map_policy_t::hybrid);
        rejections();
        receipts();
        verification();
        damage();
        binding_checks();
        hidden_slack();
        fork_edits(argv[0]);
    });
}
