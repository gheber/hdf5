#include <filesystem>
#include <fstream>

#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;
namespace fs = std::filesystem;

namespace {

// Damage only objects in the private scratch lineage. Resolve pack B through C1, not directory order.
fs::path
pack_b(const c1_fixture_t &f)
{
    const auto commit = read_commit(*f.store, format_hex64(f.c1)).value();
    const auto leaf   = read_node(*f.store, format_hex64(commit.root_node_id)).value();
    CHECK(leaf.slots[1].object_id == leaf.slots[2].object_id && leaf.slots[1].byte_offset == 64);
    return f.dir.lineage_root() / "packs" / format_hex64(leaf.slots[1].object_id);
}

void
damage(const fs::path &path, errc_t code, std::size_t offset, unsigned trim = 1)
{
    std::fprintf(stderr, "damage %s: %s\n", path.c_str(), to_string(code).data());
    if (code == errc_t::not_found)
        CHECK(fs::remove(path));
    else if (code == errc_t::short_object)
        fs::resize_file(path, fs::file_size(path) - trim);
    else {
        CHECK(code == errc_t::corrupt);
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        char         byte;
        CHECK(file.seekg(offset).get(byte));
        CHECK(file.seekp(offset).put(byte ^ 1));
        file.close();
        CHECK(file);
    }
}

void
failed_read(session_t &session, std::uint64_t addr, errc_t code)
{
    const std::vector<std::byte> sentinel(32, std::byte{0xa5});
    auto                         out = sentinel;
    check_error(session.read(addr, out), code);
    CHECK(out == sentinel && !session.sticky_error() && session.state() == session_state_t::open);
}

void
failed_export(object_store_t &store, const sha256_t &id, errc_t code, const engine_config_t &cfg = {})
{
    // Each snapshot fits in the first export request.
    bool emitted = false;
    check_error(export_commit(store, id, cfg,
                              [&](auto) -> result_t<void> {
                                  emitted = true;
                                  return {};
                              }),
                code);
    CHECK(!emitted);
}

void
commit_damage(errc_t code)
{
    c1_fixture_t f;
    damage(f.dir.lineage_root() / "commits" / format_hex64(f.c1), code, k_commit_header_bytes);
    counted_store_t calls(*f.store);
    check_error(session_t::open_branch_read(calls, "main", {}), code);
    check_error(session_t::open_branch_write(calls, "main", {}), code);
    check_error(session_t::open_commit(calls, f.c1, {}), code);
    failed_export(calls, f.c1, code);
    const auto forked = fork_branch(calls, f.c1, "side");
    CHECK(forked.status == publish_status_t::refused && forked.error.code == code);
    CHECK(forked.error.reason == reason_t::none && forked.head == ref_head_t{} &&
          is_all_zero(forked.commit_id));
    CHECK(calls.writes() == 0);
}

void
mapping_damage(errc_t code, bool pack)
{
    c1_fixture_t f;
    if (pack)
        damage(pack_b(f), code, 64 + 7, 4);
    else {
        const auto commit = read_commit(*f.store, format_hex64(f.c1)).value();
        damage(f.dir.lineage_root() / "nodes" / format_hex64(commit.root_node_id), code, k_node_header_bytes);
    }
    counted_store_t calls(*f.store);
    auto            cold = [&] {
        auto reader = session_t::open_commit(calls, f.c1, {}).value();
        CHECK(reader->set_eoa(16384));
        return reader;
    };
    failed_read(*cold(), 4096, code); // Below B: a fallback to the healthy base would succeed.
    if (pack) {
        failed_read(*cold(), 4080, code); // First 16 bytes are readable from pack A.
        const auto expected = reference_snapshots().front();
        check_bytes(*cold(), 0, std::span(expected).first(4096));
        if (code == errc_t::corrupt)
            check_bytes(*cold(), 8192, std::span(expected).subspan(8192, 4096));
        else
            failed_read(*cold(), 9000, code);
    }
    failed_export(calls, f.c1, code);
    CHECK(calls.external_reads == 0 && calls.writes() == 0);
}

void
masked_leaf_damage(errc_t code)
{
    scratch_dir_t  dir{"masked_leaf"};
    auto           store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    genesis_spec_t spec;
    spec.branch = "main";
    CHECK(create_genesis(*store, spec).status == publish_status_t::published);
    const auto page  = t1_write_payload(1, 4096);
    auto       first = session_t::open_branch_write(*store, "main", {}).value();
    CHECK(first->set_eoa(page.size()) && first->write(0, page));
    const auto original = first->publish();
    CHECK(original.status == publish_status_t::published);
    const auto prior  = read_ref(*store, "main").value();
    const auto commit = read_commit(*store, format_hex64(original.commit_id)).value();

    counted_store_t calls(*store);
    auto            writer = session_t::open_branch_write(calls, "main", {}).value();
    CHECK(writer->set_eoa(page.size()));
    check_bytes(*writer, 0, page); // Warm the node cache before damaging only the leaf.
    damage(dir.lineage_root() / "nodes" / format_hex64(commit.root_node_id), code, k_node_header_bytes);
    CHECK(writer->set_eoa(0) && writer->truncate());
    CHECK(writer->set_eoa(page.size()) && writer->write(0, page));
    const auto result = writer->publish();
    if (code == errc_t::not_found) {
        CHECK(result.status == publish_status_t::published && calls.refs == 1);
        auto reader = session_t::open_branch_read(*store, "main", {}).value();
        check_reader(*reader, result.commit_id, page, 0);
        CHECK(calls.nodes == 1);
    }
    else {
        CHECK(result.status == publish_status_t::refused && result.error.code == code);
        CHECK(result.error.reason == reason_t::none);
        CHECK(calls.nodes == 0 && calls.commits == 0 && calls.refs == 0);
        check_ref(*store, "main", prior);
    }
}

void
base_damage(errc_t code)
{
    base_fixture_t f;
    damage(f.dir.external_root() / "base", code, 7);
    engine_config_t cfg;
    cfg.base_verify = base_verify_t::on;
    auto reader     = session_t::open_commit(*f.store, f.genesis, cfg).value();
    CHECK(reader->set_eoa(16384));
    failed_read(*reader, 0, code);
    failed_read(*reader, 8192, code); // Size and digest apply even outside the damaged range.
    failed_export(*f.store, f.genesis, code, cfg);
    auto trusted = session_t::open_commit(*f.store, f.genesis, {}).value();
    if (code == errc_t::corrupt) {
        auto expected = t1_base();
        expected[7] ^= std::byte{1};
        check_reader(*trusted, f.genesis, expected, 16384);
    }
    else {
        CHECK(trusted->set_eoa(16384));
        failed_read(*trusted, 0, code);
    }
}

enum class staged_case_t { damaged, restored, replaced, trimmed };

void
staged_damage(staged_case_t action)
{
    c1_fixture_t    f;
    const auto      prior = read_ref(*f.store, "main").value();
    counted_store_t calls(*f.store);
    auto            writer   = session_t::open_branch_write(calls, "main", {}).value();
    auto            expected = reference_snapshots().front();
    const auto      first = t1_write_payload(3, 4096), second = t1_write_payload(4, 4096);
    std::ranges::copy(first, expected.begin());
    std::ranges::copy(second, expected.begin() + 4096);
    const auto pages = std::span(expected).first(8192);
    CHECK(writer->set_eoa(16384) && writer->write(0, pages) && writer->flush());
    const auto path = f.dir.lineage_root() / "packs" / sha256_hex(encode_pack(12, pages).value()).value();
    damage(path, errc_t::corrupt, 64 + 4096);
    failed_read(*writer, 4080, errc_t::corrupt); // Neither C1's slot nor the base may substitute.
    check_bytes(*writer, 0, first);              // The other slot in this pack is still good.

    if (action == staged_case_t::restored) {
        damage(path, errc_t::corrupt, 64 + 4096); // Undo the flip; publication must still recheck.
        check_bytes(*writer, 4096, second);
    }
    else if (action == staged_case_t::replaced) {
        const auto replacement = t1_write_payload(5, 4096);
        CHECK(writer->write(4096, replacement));
        std::ranges::copy(replacement, expected.begin() + 4096);
    }
    else if (action == staged_case_t::trimmed) {
        CHECK(writer->set_eoa(4096) && writer->truncate());
        expected.resize(4096);
    }
    const auto before  = calls.pack_stats;
    const auto result  = writer->publish();
    const bool recheck = action == staged_case_t::damaged || action == staged_case_t::restored;
    CHECK(calls.pack_stats == before + recheck && !writer->sticky_error());
    if (action == staged_case_t::damaged) {
        CHECK(result.status == publish_status_t::refused && writer->state() == session_state_t::refused);
        CHECK(result.error.code == errc_t::corrupt && result.error.reason == reason_t::none);
        CHECK(is_all_zero(result.commit_id) && result.head == ref_head_t{});
        CHECK(!calls.nodes && !calls.commits && !calls.refs);
        check_ref(*f.store, "main", prior);
        CHECK(writer->abort());
    }
    else {
        CHECK(result.status == publish_status_t::published && calls.refs == 1);
        auto reader = session_t::open_branch_read(*f.store, "main", {}).value();
        check_reader(*reader, result.commit_id, expected, action == staged_case_t::trimmed ? 4096 : 5000);
    }
}

void
export_failures()
{
    base_fixture_t        f;
    constexpr std::size_t chunk  = 1U << 20;
    const auto            tail   = t1_write_payload(3, 4096);
    auto                  writer = session_t::open_branch_write(*f.store, "main", {}).value();
    CHECK(writer->set_eoa(chunk + 8192) && writer->write(chunk + 4096, tail));
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    auto prefix = t1_base();
    prefix.resize(chunk);
    counted_store_t calls(*f.store);
    unsigned        sent    = 0;
    const auto      stopped = export_commit(calls, result.commit_id, {}, [&](auto bytes) -> result_t<void> {
        ++sent;
        CHECK(std::ranges::equal(bytes, prefix));
        return std::unexpected(objstore::error_t{errc_t::io_error, "sink full"});
    });
    check_error(stopped, errc_t::io_error);
    CHECK(stopped.error().message == "sink full" && sent == 1 && calls.pack_stats == 0);

    // The first chunk is intact. Do not emit even the readable part of the second chunk.
    const auto id = sha256_hex(encode_pack(12, tail).value()).value();
    damage(f.dir.lineage_root() / "packs" / id, errc_t::corrupt, 64);
    std::vector<std::byte> emitted;
    check_error(export_bytes(calls, result.commit_id, emitted), errc_t::corrupt);
    CHECK(emitted == prefix && calls.pack_stats == 1);
}

// N10: prepare the first page successfully, then lose the second page during resolution.
void
failed_resolution(bool shrink)
{
    c1_fixture_t f;
    auto         writer   = session_t::open_branch_write(*f.store, "main", {}).value();
    auto         expected = reference_snapshots().front();
    const auto   staged = t1_write_payload(3, 4096), dirty = t1_write_payload(4, 4096);
    CHECK(writer->set_eoa(16384) && writer->write(8192, staged) && writer->flush());
    CHECK(writer->write(12288, dirty));
    std::ranges::copy(staged, expected.begin() + 8192);
    std::ranges::copy(dirty, expected.begin() + 12288);
    const auto path  = pack_b(f);
    const auto saved = f.dir.external_root() / "saved";
    fs::rename(path, saved);
    failed_read(*writer, 4080, errc_t::not_found);
    if (shrink) {
        CHECK(writer->set_eoa(4500));
        check_error(writer->truncate(), errc_t::not_found);
        CHECK(writer->eoa() == 4500);
    }
    else
        check_error(writer->write(0, t1_write_payload(5, 4097)), errc_t::not_found);
    CHECK(writer->sticky_error() && writer->sticky_error()->code == errc_t::not_found);
    CHECK(writer->eof() == 16384 && writer->base_limit() == 5000 && writer->stats().mask_from == 4);
    CHECK(writer->stats().dirty == 1 && writer->stats().staged == 1);
    fs::rename(saved, path);
    CHECK(writer->set_eoa(16384));
    check_bytes(*writer, 0, expected);
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::refused && result.error.reason == reason_t::sticky_error);
    CHECK(result.error.code == errc_t::not_found && writer->state() == session_state_t::refused);
}

} // namespace

int
main()
{
    return run_test_main([] {
        for (auto code : {errc_t::not_found, errc_t::short_object, errc_t::corrupt}) {
            commit_damage(code);
            mapping_damage(code, false);
            mapping_damage(code, true);
            masked_leaf_damage(code);
            base_damage(code);
        }
        staged_damage(staged_case_t::damaged);
        staged_damage(staged_case_t::restored);
        staged_damage(staged_case_t::replaced);
        staged_damage(staged_case_t::trimmed);
        export_failures();
        failed_resolution(false);
        failed_resolution(true);
    });
}
