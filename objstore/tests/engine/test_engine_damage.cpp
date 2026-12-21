#include <filesystem>
#include <fstream>

#include "test_journal.hpp"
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
failed_read(session_t &session, std::uint64_t addr, errc_t code,
            session_state_t state = session_state_t::open)
{
    const std::vector<std::byte> sentinel(32, std::byte{0xa5});
    auto                         out = sentinel;
    check_error(session.read(addr, out), code);
    CHECK(out == sentinel && !session.sticky_error() && session.state() == state);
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
    objstore_test::test_journal_t owner;
    c1_fixture_t                  f;
    damage(f.dir.lineage_root() / "commits" / format_hex64(f.c1), code, k_commit_header_bytes);
    counted_store_t calls(*f.store);
    check_error(session_t::open_branch_read(calls, "main", {}), code);
    check_error(session_t::open_branch_write(calls, *owner.journal, "main", {}), code);
    check_error(session_t::open_commit(calls, f.c1, {}), code);
    failed_export(calls, f.c1, code);
    const auto forked = fork_branch(calls, *owner.journal, f.c1, "side");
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
check_refusal(session_t &writer, const publish_result_t &result, errc_t code, counted_store_t &calls,
              const loaded_ref_t &prior)
{
    CHECK(result.status == publish_status_t::refused && writer.state() == session_state_t::refused);
    CHECK(result.error.code == code && result.error.reason == reason_t::none && !writer.sticky_error());
    CHECK(is_all_zero(result.commit_id) && result.head == ref_head_t{});
    CHECK(!calls.nodes && !calls.commits && !calls.refs);
    check_ref(calls, "main", prior);
    CHECK(writer.abort() && writer.state() == session_state_t::aborted);
}

void
identical_leaf(errc_t code, bool warm, std::size_t cutoff)
{
    objstore_test::test_journal_t owner;
    scratch_dir_t                 dir{"masked_leaf"};
    auto           store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    genesis_spec_t spec;
    spec.branch = "main";
    CHECK(create_genesis(*store, *owner.journal, spec).status == publish_status_t::published);
    const auto page  = t1_write_payload(1, 4096);
    auto       first = session_t::open_branch_write(*store, *owner.journal, "main", {}).value();
    CHECK(first->set_eoa(8192) && first->write(4096, page));
    const auto original = first->publish();
    CHECK(original.status == publish_status_t::published);
    const auto prior  = read_ref(*store, "main").value();
    const auto commit = read_commit(*store, format_hex64(original.commit_id)).value();

    counted_store_t calls(*store);
    auto            writer = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(8192));
    if (warm)
        check_bytes(*writer, 4096, page);
    if (code != errc_t::ok)
        damage(dir.lineage_root() / "nodes" / format_hex64(commit.root_node_id), code, k_node_header_bytes);
    if (cutoff < 8192)
        CHECK(writer->set_eoa(cutoff) && writer->truncate());
    CHECK(writer->set_eoa(8192) && writer->write(4096, page));
    const auto result  = writer->publish();
    const bool restore = cutoff == 0 && code == errc_t::not_found;
    if (code == errc_t::ok || restore) {
        CHECK(result.status == publish_status_t::published && calls.refs == 1);
        auto                   reader = session_t::open_branch_read(*store, "main", {}).value();
        std::vector<std::byte> expected(8192);
        std::ranges::copy(page, expected.begin() + 4096);
        check_reader(*reader, result.commit_id, expected, 0);
        CHECK(calls.nodes == static_cast<unsigned>(restore));
    }
    else
        check_refusal(*writer, result, code, calls, prior);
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

enum class staged_case_t { damaged, restored, replaced, trimmed, bad_header };

void
staged_damage(staged_case_t action)
{
    objstore_test::test_journal_t owner;
    c1_fixture_t                  f;
    const auto                    prior = read_ref(*f.store, "main").value();
    counted_store_t               calls(*f.store);
    auto       writer   = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    auto       expected = reference_snapshots().front();
    const auto first = t1_write_payload(3, 4096), second = t1_write_payload(4, 4096);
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
    else if (action == staged_case_t::trimmed || action == staged_case_t::bad_header) {
        CHECK(writer->set_eoa(4096) && writer->truncate());
        expected.resize(4096);
        if (action == staged_case_t::bad_header)
            damage(path, errc_t::corrupt, 0); // The cached header would let the surviving page pass.
    }
    const auto before = calls.pack_stats;
    const auto result = writer->publish();
    if (action == staged_case_t::bad_header)
        failed_read(*writer, 0, errc_t::corrupt, session_state_t::refused);
    if (action == staged_case_t::damaged || action == staged_case_t::bad_header)
        check_refusal(*writer, result, errc_t::corrupt, calls, prior);
    else {
        CHECK(result.status == publish_status_t::published && calls.refs == 1);
        auto           reader     = session_t::open_branch_read(*f.store, "main", {}).value();
        const unsigned surviving  = action == staged_case_t::restored ? 2 : 1;
        const unsigned final_puts = action == staged_case_t::replaced;
        CHECK(calls.pack_stats == before + final_puts + surviving && !writer->sticky_error());
        check_reader(*reader, result.commit_id, expected, action == staged_case_t::trimmed ? 4096 : 5000);
    }
}

void
two_suspect_packs()
{
    objstore_test::test_journal_t owner;
    base_fixture_t                f;
    const auto                    prior = read_ref(*f.store, "main").value();
    counted_store_t               calls(*f.store);
    auto writer = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(writer->eof()));
    // Separate flushes put both pages at the same offset in distinct packs.
    auto stage_damaged = [&](std::uint64_t addr, const auto &page) {
        CHECK(writer->write(addr, page) && writer->flush());
        const auto id   = sha256_hex(encode_pack(12, page).value()).value();
        const auto path = f.dir.lineage_root() / "packs" / id;
        damage(path, errc_t::corrupt, k_pack_header_bytes);
        failed_read(*writer, addr, errc_t::corrupt);
        return path;
    };
    const auto first  = stage_damaged(0, t1_write_payload(3, 4096));
    const auto second = stage_damaged(4096, t1_write_payload(4, 4096));
    CHECK(first != second);
    damage(first, errc_t::corrupt, k_pack_header_bytes); // Restore only the first staged page.
    const auto before = calls.pack_stats;
    const auto result = writer->publish();
    CHECK(calls.pack_stats == before + 2);
    check_refusal(*writer, result, errc_t::corrupt, calls, prior);
}

// Separate required upload evidence from the bounded suspect-slice check. Only the
// current PUT can trigger a size/version check or (for reuse) a full digest read.
struct pack_reads_t : counted_store_t {
    using counted_store_t::counted_store_t;
    std::string allowed;
    unsigned    headers = 0, pages = 0;
    std::string upload;
    unsigned    stats_left = 0;

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> bytes) override
    {
        CHECK(!stats_left);
        auto result = counted_store_t::put_immutable(kind, id, bytes);
        if (result && kind == immutable_kind_t::pack) {
            upload     = id;
            stats_left = result->created ? 1 : 2;
        }
        return result;
    }

    result_t<object_meta_t>
    stat_immutable(immutable_kind_t kind, std::string_view id) override
    {
        if (kind == immutable_kind_t::pack && stats_left) {
            CHECK(id == upload);
            --stats_left;
        }
        else
            CHECK(kind != immutable_kind_t::pack || id == allowed);
        return counted_store_t::stat_immutable(kind, id);
    }
    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        CHECK(kind != immutable_kind_t::pack || (stats_left == 1 && id == upload));
        return counted_store_t::get_immutable(kind, id, limit);
    }
    result_t<void>
    get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        if (kind == immutable_kind_t::pack) {
            CHECK(id == allowed);
            headers += offset == 0;
            pages += out.size() == 4096;
        }
        return counted_store_t::get_immutable_range(kind, id, offset, out);
    }
};

enum class layout_t { alias, siblings, isolated };

void
shared_damage(layout_t layout, staged_case_t action, errc_t code)
{
    objstore_test::test_journal_t owner;
    base_fixture_t                f;
    const auto                    prior = read_ref(*f.store, "main").value();
    pack_reads_t                  calls(*f.store);
    auto       writer   = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    auto       expected = t1_base();
    const auto p = t1_write_payload(3, 4096), q = t1_write_payload(4, 4096);
    const auto r = t1_write_payload(5, 4096);
    CHECK(writer->set_eoa(expected.size()));
    auto stage = [&](std::size_t addr, const auto &data) {
        CHECK(writer->write(addr, data) && writer->flush());
        std::ranges::copy(data, expected.begin() + addr);
    };
    // Separate flushes of P share one offset. In the sibling case Q and P share a pack.
    stage(0, layout == layout_t::alias ? p : r);
    if (layout == layout_t::siblings) {
        auto pair = q;
        pair.insert(pair.end(), p.begin(), p.end());
        stage(4096, pair);
        calls.allowed = sha256_hex(encode_pack(12, pair).value()).value();
    }
    else {
        stage(4096, q);
        stage(8192, p);
        calls.allowed = sha256_hex(encode_pack(12, p).value()).value();
    }
    const auto path = f.dir.lineage_root() / "packs" / calls.allowed;
    if (code != errc_t::ok) {
        damage(path, code, k_pack_header_bytes);
        failed_read(*writer, 8192, code);
    }
    if (action == staged_case_t::trimmed) {
        CHECK(writer->set_eoa(8192) && writer->truncate());
        expected.resize(8192);
    }
    else if (action == staged_case_t::replaced) {
        CHECK(writer->write(8192, r));
        std::ranges::copy(r, expected.begin() + 8192);
    }
    else if (action == staged_case_t::restored) {
        if (code == errc_t::not_found)
            CHECK(writer->write(8192, p)); // Final staging recreates this suspect id.
        else
            damage(path, code, k_pack_header_bytes); // Undo the flip, keeping both aliases.
    }

    const bool discard = action == staged_case_t::trimmed || action == staged_case_t::replaced;
    const bool recheck = code != errc_t::ok && !(discard && layout == layout_t::isolated);
    if (!recheck)
        calls.allowed.clear();
    calls.headers = calls.pages = 0;
    const auto result           = writer->publish();
    CHECK(!calls.stats_left && calls.headers == static_cast<unsigned>(recheck));
    if (recheck && action != staged_case_t::restored)
        check_refusal(*writer, result, code, calls, prior);
    else {
        CHECK(result.status == publish_status_t::published && calls.refs == 1);
        CHECK(calls.pages == static_cast<unsigned>(recheck)); // Even two aliases need only one check.
        auto reader = session_t::open_branch_read(*f.store, "main", {}).value();
        check_reader(*reader, result.commit_id, expected, expected.size());
    }
}

void
export_failures()
{
    objstore_test::test_journal_t owner;
    base_fixture_t                f;
    constexpr std::size_t         chunk = 1U << 20;
    const auto                    tail  = t1_write_payload(3, 4096);
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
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
    objstore_test::test_journal_t owner;
    c1_fixture_t                  f;
    auto       writer   = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    auto       expected = reference_snapshots().front();
    const auto staged = t1_write_payload(3, 4096), dirty = t1_write_payload(4, 4096);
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
            base_damage(code);
        }
        for (auto code : {errc_t::ok, errc_t::not_found, errc_t::short_object, errc_t::corrupt})
            for (bool warm : {false, true})
                for (auto cutoff : {0, 4096, 8192})
                    identical_leaf(code, warm, cutoff);
        staged_damage(staged_case_t::damaged);
        staged_damage(staged_case_t::restored);
        staged_damage(staged_case_t::replaced);
        staged_damage(staged_case_t::trimmed);
        staged_damage(staged_case_t::bad_header);
        two_suspect_packs();
        for (auto action : {staged_case_t::trimmed, staged_case_t::replaced}) {
            shared_damage(layout_t::alias, action, errc_t::corrupt);
            shared_damage(layout_t::siblings, action, errc_t::not_found);
            shared_damage(layout_t::siblings, action, errc_t::short_object);
            shared_damage(layout_t::isolated, action, errc_t::not_found);
        }
        shared_damage(layout_t::alias, staged_case_t::restored, errc_t::corrupt);
        shared_damage(layout_t::isolated, staged_case_t::restored, errc_t::not_found);
        shared_damage(layout_t::alias, staged_case_t::damaged, errc_t::ok);
        export_failures();
        failed_resolution(false);
        failed_resolution(true);
    });
}
