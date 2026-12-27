#include <filesystem>
#include <fstream>
#include <future>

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
        damage(f.dir.lineage_root() / "nodes" / format_hex64(commit.root_node_id), code,
               k_node_header_bytes + 4);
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
        damage(dir.lineage_root() / "nodes" / format_hex64(commit.root_node_id), code,
               k_node_header_bytes + 4);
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

struct node_reads_t : counted_store_t {
    using counted_store_t::counted_store_t;
    unsigned gets = 0, stats = 0;

    result_t<object_meta_t>
    stat_immutable(immutable_kind_t kind, std::string_view id) override
    {
        stats += kind == immutable_kind_t::node;
        return counted_store_t::stat_immutable(kind, id);
    }
    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        gets += kind == immutable_kind_t::node;
        return counted_store_t::get_immutable(kind, id, limit);
    }
};

void
shared_node_damage()
{
    c1_fixture_t    f;
    node_reads_t    calls(*f.store);
    node_cache_t    cache(calls, 1), disabled(calls, 0);
    engine_config_t cfg;
    cfg.shared_node_cache = &cache;
    const auto expected   = reference_snapshots().front();
    auto       commit     = read_commit(*f.store, format_hex64(f.c1)).value();
    const auto path       = f.dir.lineage_root() / "nodes" / format_hex64(commit.root_node_id);
    const auto saved      = f.dir.external_root() / "saved_node";
    CHECK(fs::copy_file(path, saved));

    auto open = [&](const engine_config_t &config) {
        auto reader = session_t::open_commit(calls, f.c1, config).value();
        CHECK(reader->set_eoa(expected.size()));
        return reader;
    };
    auto read = [&](session_t &reader, bool warm) {
        calls.gets = calls.stats = 0;
        check_bytes(reader, 4096, std::span(expected).subspan(4096, 32));
        CHECK(calls.gets == !warm && calls.stats == warm);
    };
    read(*open(cfg), false);
    read(*open(cfg), true);
    for (auto code : {errc_t::not_found, errc_t::short_object, errc_t::corrupt}) {
        if (code == errc_t::corrupt)
            fs::resize_file(path, fs::file_size(path) + 1);
        else
            damage(path, code, 0);
        auto reader = session_t::open_branch_read(calls, "main", cfg).value();
        CHECK(reader->pinned_commit() == f.c1 && reader->set_eoa(expected.size()));
        calls.gets = calls.stats = 0;
        failed_read(*reader, 4096, code);
        CHECK(!calls.gets && calls.stats == 1);
        CHECK(fs::copy_file(saved, path, fs::copy_options::overwrite_existing));
        read(*reader, false); // Failed stat must evict; retry in the same session.
        read(*open(cfg), true);
    }

    // A second store object cannot borrow the cache, even for the same lineage.
    check_error(session_t::open_commit(*f.store, f.c1, cfg), errc_t::invalid_argument, reason_t::bad_config);
    check_error(session_t::open_branch_read(*f.store, "main", cfg), errc_t::invalid_argument,
                reason_t::bad_config);

    // The same digest is now requested as an internal node, not a leaf.
    commit.height    = 2;
    const auto wrong = write_commit(*f.store, commit).value().id;
    auto       bad   = session_t::open_commit(calls, wrong, cfg).value();
    CHECK(bad->set_eoa(commit.eof));
    calls.gets = calls.stats = 0;
    failed_read(*bad, 0, errc_t::corrupt);
    CHECK(!calls.gets && calls.stats == 1);

    engine_config_t zero;
    zero.shared_node_cache = &disabled;
    read(*open(zero), false);
    read(*open(zero), false);
    cfg.node_cache_max = 0;
    read(*open(cfg), false);
    read(*open(cfg), true);
    // Same-size damage distinguishes a shared hit from a fresh digest check.
    damage(path, errc_t::corrupt, k_node_header_bytes + 4);
    read(*open(cfg), true);
    failed_read(*open({}), 4096, errc_t::corrupt);
    failed_read(*open(zero), 4096, errc_t::corrupt);
    failed_export(calls, f.c1, errc_t::corrupt, cfg);
    objstore_test::test_journal_t owner;
    auto writer = session_t::open_branch_write(calls, *owner.journal, "main", cfg).value();
    CHECK(writer->set_eoa(commit.eof));
    failed_read(*writer, 4096, errc_t::corrupt);
    CHECK(writer->abort());
}

void
shared_node_eviction()
{
    c1_fixture_t                  f;
    objstore_test::test_journal_t owner;
    const auto                    snaps = reference_snapshots();
    node_cache_t                  cache(*f.store, 1);
    engine_config_t               cfg;
    cfg.shared_node_cache = &cache;
    auto check            = [&](const sha256_t &id, unsigned index) {
        auto reader = session_t::open_commit(*f.store, id, cfg).value();
        CHECK(reader->set_eoa(reader->eof()));
        check_bytes(*reader, 8192, std::span(snaps[index]).subspan(8192, 32));
    };
    check(f.c1, 0);
    auto       writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    const auto c2     = write_c2(*writer);
    const auto root   = read_commit(*f.store, format_hex64(f.c1)).value().root_node_id;
    const auto path   = f.dir.lineage_root() / "nodes" / format_hex64(root);
    damage(path, errc_t::corrupt, k_node_header_bytes + 4);
    check(f.c1, 0);
    check(c2, 1); // The second root displaces C1, forcing a digest check.
    auto cold = session_t::open_commit(*f.store, f.c1, cfg).value();
    CHECK(cold->set_eoa(cold->eof()));
    failed_read(*cold, 8192, errc_t::corrupt);
    damage(path, errc_t::corrupt, k_node_header_bytes + 4);

    auto alternate = [&](unsigned start) {
        for (unsigned i = 0; i < 16; ++i) {
            const auto index = (start + i) % 2;
            check(index ? c2 : f.c1, index);
        }
    };
    auto other = std::async(std::launch::async, alternate, 1);
    alternate(0);
    other.get();
}

// These traffic assertions exercise physical header and checksum caching. Keep
// a conventional mapping even when the writer creates compact leaves by default.
struct conventional_fixture_t : c1_fixture_t {
    conventional_fixture_t()
    {
        auto commit = read_commit(*store, format_hex64(c1)).value();
        auto leaf   = read_node(*store, format_hex64(commit.root_node_id)).value();
        leaf.packs.clear();
        commit.root_node_id = write_node(*store, leaf).value().id;
        commit.op_id        = mint_id128().value();
        c1                  = write_commit(*store, commit).value().id;
        const auto prior    = read_ref(*store, "main").value();
        CHECK(advance_ref(*store, "main", prior, c1).outcome == cas_outcome_t::ok);
    }
};

void
page_cache()
{
    CHECK(engine_config_t{}.page_cache_max == 0);
    auto with_cache = [](std::size_t max) {
        engine_config_t cfg;
        cfg.page_cache_max = max;
        return cfg;
    };

    conventional_fixture_t f;
    const auto             expected = reference_snapshots().front();
    const auto             b_path   = pack_b(f);
    counted_store_t        calls(*f.store);
    auto                   step = [&](unsigned expected_reads, unsigned expected_stats, auto &&fn) {
        const auto before_reads = calls.reads;
        const auto before_stats = calls.pack_stats;
        fn();
        CHECK(calls.reads - before_reads == expected_reads);
        CHECK(calls.pack_stats - before_stats == expected_stats);
    };

    // Default 0 disables page caching while retaining the per-session header cache.
    {
        auto reader = session_t::open_commit(calls, f.c1, {}).value();
        CHECK(reader->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 4096)); });
        step(3, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
    }

    // Cold/warm subranges, cross-page reads, and direct-mapped modulo collisions.
    {
        auto reader = session_t::open_branch_read(calls, "main", with_cache(2)).value();
        CHECK(reader->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*reader, 17, std::span(expected).subspan(17, 99)); });
        step(1, 1, [&] { check_bytes(*reader, 3000, std::span(expected).subspan(3000, 500)); });
        step(1, 1, [&] { check_bytes(*reader, 0, std::span(expected).first(4096)); });

        // Warm page 0 tail (1) + cold page 1 fill in slot 1 (4).
        step(5, 2, [&] { check_bytes(*reader, 4080, std::span(expected).subspan(4080, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 4990, std::span(expected).subspan(4990, 100)); });

        // Page 2 maps to 2 % 2 == 0, evicting page 0; pack B's header is already warm (3).
        step(3, 1, [&] { check_bytes(*reader, 9000, std::span(expected).subspan(9000, 17)); });
        step(1, 1, [&] { check_bytes(*reader, 8192, std::span(expected).subspan(8192, 128)); });
        step(1, 1, [&] { check_bytes(*reader, 4120, std::span(expected).subspan(4120, 80)); });
        step(3, 1, [&] { check_bytes(*reader, 64, std::span(expected).subspan(64, 64)); });
    }

    // New sessions start cold; single-slot collisions distinguish pack digest and byte offset.
    {
        auto reader = session_t::open_commit(calls, f.c1, with_cache(1)).value();
        CHECK(reader->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*reader, 0, std::span(expected).first(4096)); });
        step(1, 1, [&] { check_bytes(*reader, 128, std::span(expected).subspan(128, 64)); });
        // Same byte_offset (64) as page 0, different pack digest (pack B).
        step(4, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
        // Same pack digest (pack B) as page 1, different byte_offset (4160).
        step(3, 1, [&] { check_bytes(*reader, 8192, std::span(expected).subspan(8192, 64)); });
    }

    // Native extent slots share raw slot offset 64 and differ only by adjusted byte offset.
    {
        std::vector<std::byte> span(256 * 4096);
        for (std::size_t i = 0; i < span.size(); ++i)
            span[i] = static_cast<std::byte>(((i / 4096) * 13 + (i % 251) + 1) & 255);
        const auto ext_pack = write_pack(*f.store, 12, span).value();
        node_t     ext_root;
        ext_root.level          = 1;
        ext_root.slots[0]       = {slot_kind_t::native_extent, ext_pack.id, 64};
        auto ext_commit         = read_commit(*f.store, format_hex64(f.c1)).value();
        ext_commit.op_id        = mint_id128().value();
        ext_commit.eof          = span.size();
        ext_commit.height       = 2;
        ext_commit.root_node_id = write_node(*f.store, ext_root).value().id;
        const auto ext_id       = write_commit(*f.store, ext_commit).value().id;

        auto reader = session_t::open_commit(calls, ext_id, with_cache(2)).value();
        CHECK(reader->set_eoa(span.size()));
        step(5, 1, [&] { check_bytes(*reader, 0, std::span(span).first(64)); });
        step(1, 1, [&] { check_bytes(*reader, 200, std::span(span).subspan(200, 64)); });
        step(3, 1, [&] { check_bytes(*reader, 2 * 4096, std::span(span).subspan(2 * 4096, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 2 * 4096 + 96, std::span(span).subspan(2 * 4096 + 96, 64)); });
    }

    // Corrupt fill evicts pack B (including warm sibling page 1) and its header, then retries cleanly.
    {
        auto reader = session_t::open_commit(calls, f.c1, with_cache(4)).value();
        CHECK(reader->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*reader, 0, std::span(expected).first(64)); });
        step(4, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 4200, std::span(expected).subspan(4200, 64)); });

        damage(b_path, errc_t::corrupt, 64 + 4096 + 7);
        step(3, 1, [&] { failed_read(*reader, 8192, errc_t::corrupt); });
        step(4, 1, [&] { failed_read(*reader, 8192, errc_t::corrupt); });
        step(4, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
        step(3, 1, [&] { failed_read(*reader, 8192, errc_t::corrupt); });
        damage(b_path, errc_t::corrupt, 64 + 4096 + 7);
        step(4, 1, [&] { check_bytes(*reader, 8192, std::span(expected).subspan(8192, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 9000, std::span(expected).subspan(9000, 32)); });
    }

    // Deletion or truncation after warming fails on stat (1), preserves caller output, and evicts pack +
    // header.
    const auto saved = f.dir.external_root() / "saved_pack_b";
    CHECK(fs::copy_file(b_path, saved));
    for (auto code : {errc_t::not_found, errc_t::short_object}) {
        auto reader = session_t::open_commit(calls, f.c1, with_cache(4)).value();
        CHECK(reader->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*reader, 0, std::span(expected).first(64)); });
        step(4, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
        step(3, 1, [&] { check_bytes(*reader, 8192, std::span(expected).subspan(8192, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 32)); });
        step(1, 1, [&] { check_bytes(*reader, 9000, std::span(expected).subspan(9000, 17)); });

        damage(b_path, code, 0, 4);
        step(1, 1, [&] { failed_read(*reader, 4096, code); });
        failed_read(*reader, 4080, code);

        (void)fs::remove(b_path);
        CHECK(fs::copy_file(saved, b_path));
        step(4, 1, [&] { check_bytes(*reader, 8192, std::span(expected).subspan(8192, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 8300, std::span(expected).subspan(8300, 64)); });
    }

    // Trailing bytes appended after warming fail the size check on a hit and evict the pack.
    {
        auto reader = session_t::open_commit(calls, f.c1, with_cache(4)).value();
        CHECK(reader->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*reader, 0, std::span(expected).first(64)); });
        step(4, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 4200, std::span(expected).subspan(4200, 64)); });

        const auto size = fs::file_size(b_path);
        fs::resize_file(b_path, size + 1);
        step(1, 1, [&] { failed_read(*reader, 4096, errc_t::corrupt); });
        failed_read(*reader, 4200, errc_t::corrupt);
        fs::resize_file(b_path, size);
        step(4, 1, [&] { check_bytes(*reader, 4096, std::span(expected).subspan(4096, 64)); });
        step(1, 1, [&] { check_bytes(*reader, 4200, std::span(expected).subspan(4200, 64)); });
    }

    // A page warmed through a valid single-page slot must not satisfy an extent whose suffix leaves the pack.
    {
        std::vector<std::byte> span(200 * 4096);
        for (std::size_t i = 0; i < span.size(); ++i)
            span[i] = static_cast<std::byte>(((i / 4096) * 7 + (i % 241) + 3) & 255);
        const auto short_pack = write_pack(*f.store, 12, span).value();
        node_t     leaf;
        leaf.level    = 0;
        leaf.slots[5] = {slot_kind_t::page, short_pack.id, 64 + 5 * 4096};
        node_t root;
        root.level    = 1;
        root.slots[0] = {slot_kind_t::child, write_node(*f.store, leaf).value().id, 0};
        // Logical page 256 + 5 resolves to the same physical slice, with 251 required pages (pack has 200).
        root.slots[1]       = {slot_kind_t::native_extent, short_pack.id, 64};
        auto commit         = read_commit(*f.store, format_hex64(f.c1)).value();
        commit.op_id        = mint_id128().value();
        commit.eof          = 512 * 4096;
        commit.height       = 2;
        commit.root_node_id = write_node(*f.store, root).value().id;
        const auto id       = write_commit(*f.store, commit).value().id;

        auto reader = session_t::open_commit(calls, id, with_cache(1)).value();
        CHECK(reader->set_eoa(commit.eof));
        check_bytes(*reader, 5 * 4096, std::span(span).subspan(5 * 4096, 64));
        step(1, 1, [&] { check_bytes(*reader, 5 * 4096 + 10, std::span(span).subspan(5 * 4096 + 10, 20)); });
        step(1, 1, [&] { failed_read(*reader, 261 * 4096, errc_t::corrupt); });
        // The failure evicted the warm page; the valid slot reads cold again and still succeeds.
        check_bytes(*reader, 5 * 4096, std::span(span).subspan(5 * 4096, 64));
    }

    // Coalescing edges: discontinuous physical pages, a pack change at a consecutive offset, a hole,
    // a partial EOF page and an all-zero tail. Every page differs, so a wrongly skipped page shows.
    {
        constexpr std::size_t psz       = 4096;
        auto                  make_pack = [](unsigned seed) {
            std::vector<std::byte> pack(8 * psz);
            for (std::size_t i = 0; i < pack.size(); ++i)
                pack[i] = static_cast<std::byte>(((i / psz) * 31 + (i % 239) + seed) & 255);
            return pack;
        };
        const auto a = make_pack(1), b = make_pack(77);
        const auto pa = write_pack(*f.store, 12, a).value(), pb = write_pack(*f.store, 12, b).value();
        // logical page -> {pack, physical page}; page 6 is a hole.
        struct src_t {
            const sha256_t               *id;
            const std::vector<std::byte> *data;
            std::size_t                   page;
        };
        const std::vector<std::pair<std::size_t, src_t>> map = {
            {0, {&pa.id, &a, 0}}, {1, {&pa.id, &a, 1}}, {2, {&pa.id, &a, 3}},
            {3, {&pa.id, &a, 2}}, {4, {&pa.id, &a, 4}}, {5, {&pb.id, &b, 5}},
            {7, {&pa.id, &a, 7}}, {8, {&pb.id, &b, 6}}, {9, {&pb.id, &b, 7}}};
        node_t leaf;
        leaf.level = 0;
        std::vector<std::byte> want(12 * psz);
        for (const auto &[pg, s] : map) {
            leaf.slots[pg] = {slot_kind_t::page, *s.id, 64 + s.page * psz};
            std::ranges::copy(std::span(*s.data).subspan(s.page * psz, psz), want.begin() + pg * psz);
        }
        node_t root;
        root.level          = 1;
        root.slots[0]       = {slot_kind_t::child, write_node(*f.store, leaf).value().id, 0};
        auto commit         = read_commit(*f.store, format_hex64(f.c1)).value();
        commit.op_id        = mint_id128().value();
        commit.eof          = 10 * psz - 1000;
        commit.base_limit   = 0;
        commit.height       = 2;
        commit.root_node_id = write_node(*f.store, root).value().id;
        const auto id       = write_commit(*f.store, commit).value().id;
        std::fill(want.begin() + commit.eof, want.end(), std::byte{0}); // Partial EOF page, then zeros.
        CHECK(std::ranges::all_of(std::span(want).subspan(6 * psz, psz),
                                  [](auto v) { return v == std::byte{0}; }));
        CHECK(want[9 * psz - 1] != std::byte{0} && want[commit.eof - 1] != std::byte{0});

        for (std::size_t slots : {1, 2, 4, 16}) {
            auto reader = session_t::open_commit(calls, id, with_cache(slots)).value();
            CHECK(reader->set_eoa(12 * psz));
            for (int pass = 0; pass < 3; ++pass) { // cold, then warm with collisions evicting runs
                check_bytes(*reader, 0, want);
                check_bytes(*reader, 100, std::span(want).subspan(100, 9 * psz + 300));
                check_bytes(*reader, 5 * psz - 1, std::span(want).subspan(5 * psz - 1, 2));
                check_bytes(*reader, 8 * psz + 7, std::span(want).subspan(8 * psz + 7, 2 * psz));
                check_bytes(*reader, 9 * psz, std::span(want).subspan(9 * psz, 3 * psz));
            }
            for (std::size_t pg = 0; pg < 12; ++pg) // Single pages after the runs warmed neighbours.
                check_bytes(*reader, pg * psz, std::span(want).subspan(pg * psz, psz));
        }

        // A run of exactly the 1 MiB cap with a cache smaller than the run: only the last pages stay warm,
        // so the next read splits into one long cold run and one short warm run.
        std::vector<std::byte> big(256 * psz);
        for (std::size_t i = 0; i < big.size(); ++i)
            big[i] = static_cast<std::byte>(((i / psz) * 5 + (i % 247) + 9) & 255);
        const auto big_pack = write_pack(*f.store, 12, big).value();
        node_t     eroot;
        eroot.level          = 1;
        eroot.slots[0]       = {slot_kind_t::native_extent, big_pack.id, 64};
        auto ecommit         = read_commit(*f.store, format_hex64(f.c1)).value();
        ecommit.op_id        = mint_id128().value();
        ecommit.eof          = big.size() - 123;
        ecommit.base_limit   = 0;
        ecommit.height       = 2;
        ecommit.root_node_id = write_node(*f.store, eroot).value().id;
        const auto eid       = write_commit(*f.store, ecommit).value().id;
        auto       exp       = big;
        std::fill(exp.begin() + ecommit.eof, exp.end(), std::byte{0});
        auto reader = session_t::open_commit(calls, eid, with_cache(3)).value();
        CHECK(reader->set_eoa(big.size() + psz));
        for (int pass = 0; pass < 2; ++pass) {
            check_bytes(*reader, 100, std::span(exp).subspan(100, exp.size() - 100));
            check_bytes(*reader, 253 * psz, std::span(exp).subspan(253 * psz, 3 * psz));
            check_bytes(*reader, 0, std::span(exp).first(1));
        }
    }

    // Writers bypass the reader page cache for both inherited and staged packs.
    {
        objstore_test::test_journal_t owner;
        auto writer = session_t::open_branch_write(calls, *owner.journal, "main", with_cache(4)).value();
        CHECK(writer->set_eoa(16384));
        step(5, 1, [&] { check_bytes(*writer, 4096, std::span(expected).subspan(4096, 64)); });
        step(3, 1, [&] { check_bytes(*writer, 4200, std::span(expected).subspan(4200, 64)); });

        const auto staged = t1_write_payload(3, 4096);
        CHECK(writer->write(0, staged) && writer->flush());
        step(4, 1, [&] { check_bytes(*writer, 0, std::span(staged).first(64)); });
        step(3, 1, [&] { check_bytes(*writer, 128, std::span(staged).subspan(128, 64)); });
        const auto staged_id = sha256_hex(encode_pack(12, staged).value()).value();
        damage(f.dir.lineage_root() / "packs" / staged_id, errc_t::corrupt, k_pack_header_bytes);
        step(3, 1, [&] { failed_read(*writer, 0, errc_t::corrupt); });
        CHECK(writer->abort());
    }
    CHECK(calls.external_reads == 0);

    // A branch reader stays pinned to its commit: warm pages survive a branch advance, a fresh reader sees
    // the tip.
    {
        c1_fixture_t    g;
        counted_store_t gcalls(*g.store);
        const auto      snaps     = reference_snapshots();
        const auto     &old_bytes = snaps[0], &new_bytes = snaps[1];
        std::size_t     diff = 0;
        while (diff < std::min(old_bytes.size(), new_bytes.size()) && old_bytes[diff] == new_bytes[diff])
            ++diff;
        CHECK(diff < std::min(old_bytes.size(), new_bytes.size()) && new_bytes.size() == 16384);

        auto warm = session_t::open_branch_read(gcalls, "main", with_cache(4)).value();
        CHECK(warm->set_eoa(16384));
        check_bytes(*warm, 4096, std::span(old_bytes).subspan(4096, 64));
        check_bytes(*warm, diff, std::span(old_bytes).subspan(diff, 1));

        objstore_test::test_journal_t owner;
        auto       writer   = session_t::open_branch_write(*g.store, *owner.journal, "main", {}).value();
        const auto advanced = write_c2(*writer);

        const auto before = gcalls.reads;
        check_bytes(*warm, 4096, std::span(old_bytes).subspan(4096, 64));
        CHECK(gcalls.reads - before == 1);
        check_bytes(*warm, diff, std::span(old_bytes).subspan(diff, 1));
        check_bytes(*warm, 0, old_bytes);

        auto fresh = session_t::open_branch_read(gcalls, "main", with_cache(4)).value();
        CHECK(fresh->pinned_commit() == advanced && warm->pinned_commit() == g.c1);
        CHECK(fresh->set_eoa(16384));
        check_bytes(*fresh, 0, new_bytes);
    }
}

// Experimental validation=reuse: only a verified warm native hit skips the pack stat. Strict runs the
// same script as the control and must still stat on every hit.
void
page_validation()
{
    CHECK(engine_config_t{}.page_validation == page_validation_t::strict);
    conventional_fixture_t f;
    const auto             expected = reference_snapshots().front();
    const auto             b_path   = pack_b(f);
    counted_store_t        calls(*f.store);
    const auto             saved = f.dir.external_root() / "saved_pack_b_reuse";
    CHECK(fs::copy_file(b_path, saved));
    auto restore = [&] {
        (void)fs::remove(b_path);
        CHECK(fs::copy_file(saved, b_path));
    };
    auto open = [&](page_validation_t mode, std::size_t slots = 4) {
        engine_config_t cfg;
        cfg.page_cache_max  = slots;
        cfg.page_validation = mode;
        auto reader         = session_t::open_commit(calls, f.c1, cfg).value();
        CHECK(reader->set_eoa(16384));
        return reader;
    };
    // Counts (reads, pack stats) spent by one call.
    auto spent = [&](auto &&fn) {
        const auto r = calls.reads, s = calls.pack_stats;
        fn();
        return std::pair{calls.reads - r, calls.pack_stats - s};
    };
    using counts_t = std::pair<unsigned, unsigned>;
    auto page      = [&](session_t &r, std::size_t pg, std::size_t len = 64) {
        check_bytes(r, pg * 4096, std::span(expected).subspan(pg * 4096, len));
    };
    auto pages = [&](session_t &r, std::size_t first, std::size_t n) {
        check_bytes(r, first * 4096, std::span(expected).subspan(first * 4096, n * 4096));
    };

    for (auto mode : {page_validation_t::strict, page_validation_t::reuse}) {
        const bool     reuse = mode == page_validation_t::reuse;
        const unsigned hit   = reuse ? 0 : 1; // Pack stats on a warm hit.

        // Cold fills are fully checked either way. Warm single and multi hits skip the stat only on reuse.
        {
            auto reader = open(mode);
            CHECK(spent([&] { page(*reader, 0); }) == (counts_t{5, 1}));
            CHECK(spent([&] { pages(*reader, 1, 2); }).second == 1); // Cold run of two pages in pack B.
            CHECK(spent([&] { page(*reader, 1, 32); }) == (counts_t{hit, hit}));
            CHECK(spent([&] { page(*reader, 0, 32); }) == (counts_t{hit, hit}));
            CHECK(spent([&] { pages(*reader, 1, 2); }) == (counts_t{hit, hit})); // Warm multi-page run.
            CHECK(spent([&] { page(*reader, 2, 32); }) == (counts_t{hit, hit}));
        }

        // A pack that vanishes or changes length after warming: strict reports it on the next hit, reuse
        // keeps serving the cached bytes (the documented risk) but still fails every cold page.
        for (auto code : {errc_t::not_found, errc_t::short_object, errc_t::corrupt}) {
            auto reader = open(mode);
            page(*reader, 0);
            pages(*reader, 1, 1); // Page 2 stays cold; pack B's header is now cached.
            if (code == errc_t::corrupt)
                fs::resize_file(b_path, fs::file_size(b_path) + 1);
            else
                damage(b_path, code, 0, 4);
            if (reuse) {
                CHECK(spent([&] { page(*reader, 1, 48); }) == (counts_t{0, 0}));
                CHECK(spent([&] { pages(*reader, 1, 1); }) == (counts_t{0, 0}));
                CHECK(spent([&] { page(*reader, 0, 48); }) == (counts_t{0, 0}));
                // Cold page 2 in the same damaged pack still stats and fails, and evicts the pack.
                CHECK(spent([&] { failed_read(*reader, 8192, code); }).second == 1);
                CHECK(spent([&] { failed_read(*reader, 4096, code); }).second == 1);
            }
            else {
                CHECK(spent([&] { failed_read(*reader, 4096, code); }) == (counts_t{1, 1}));
                CHECK(spent([&] { failed_read(*reader, 8192, code); }).second == 1);
            }
            restore();
            page(*reader, 1); // Recovery after restoring the pack works in both modes.
            page(*reader, 2);
        }

        // A multi-page warm run fails as a whole under strict and leaves the caller's buffer alone.
        if (!reuse) {
            auto reader = open(mode);
            pages(*reader, 1, 2);
            damage(b_path, errc_t::not_found, 0);
            std::vector<std::byte> out(2 * 4096, std::byte{0xa5});
            check_error(reader->read(4096, out), errc_t::not_found);
            CHECK(std::ranges::all_of(out, [](auto v) { return v == std::byte{0xa5}; }));
            restore();
        }

        // A cold page whose payload is damaged still fails its CRC while a warm sibling is reused.
        {
            auto reader = open(mode);
            page(*reader, 0);
            page(*reader, 1);
            damage(b_path, errc_t::corrupt, 64 + 4096 + 7);
            page(*reader, 1, 32);
            failed_read(*reader, 8192, errc_t::corrupt);
            damage(b_path, errc_t::corrupt, 64 + 4096 + 7); // Undo the flip.
            page(*reader, 2);
        }

        // Local range checks are not skipped: a warm page may not satisfy an extent running past the pack.
        {
            std::vector<std::byte> span(200 * 4096);
            for (std::size_t i = 0; i < span.size(); ++i)
                span[i] = static_cast<std::byte>(((i / 4096) * 7 + (i % 241) + 3) & 255);
            const auto short_pack = write_pack(*f.store, 12, span).value();
            node_t     leaf;
            leaf.level    = 0;
            leaf.slots[5] = {slot_kind_t::page, short_pack.id, 64 + 5 * 4096};
            node_t root;
            root.level          = 1;
            root.slots[0]       = {slot_kind_t::child, write_node(*f.store, leaf).value().id, 0};
            root.slots[1]       = {slot_kind_t::native_extent, short_pack.id, 64};
            auto commit         = read_commit(*f.store, format_hex64(f.c1)).value();
            commit.op_id        = mint_id128().value();
            commit.eof          = 512 * 4096;
            commit.height       = 2;
            commit.root_node_id = write_node(*f.store, root).value().id;
            const auto id       = write_commit(*f.store, commit).value().id;

            engine_config_t cfg;
            cfg.page_cache_max  = 1;
            cfg.page_validation = mode;
            auto reader         = session_t::open_commit(calls, id, cfg).value();
            CHECK(reader->set_eoa(commit.eof));
            check_bytes(*reader, 5 * 4096, std::span(span).subspan(5 * 4096, 64));
            CHECK(spent([&] {
                      check_bytes(*reader, 5 * 4096 + 10, std::span(span).subspan(5 * 4096 + 10, 20));
                  }).second == hit);
            CHECK(spent([&] { failed_read(*reader, 261 * 4096, errc_t::corrupt); }).second == hit);
            check_bytes(*reader, 5 * 4096, std::span(span).subspan(5 * 4096, 64)); // Evicted, cold again.
        }

        // No warm page means no reuse: a brand-new reader on a deleted pack fails on the cold stat.
        {
            damage(b_path, errc_t::not_found, 0);
            auto reader = open(mode);
            CHECK(spent([&] { failed_read(*reader, 4096, errc_t::not_found); }).second == 1);
            restore();
        }

        // Writers ignore the setting entirely and stat on every read.
        {
            objstore_test::test_journal_t owner;
            engine_config_t               cfg;
            cfg.page_cache_max  = 4;
            cfg.page_validation = mode;
            auto writer         = session_t::open_branch_write(calls, *owner.journal, "main", cfg).value();
            CHECK(writer->set_eoa(16384));
            page(*writer, 1);
            CHECK(spent([&] { page(*writer, 1, 32); }).second == 1);
            CHECK(writer->abort());
        }
    }
}

// Locality and the byte budget: a warm strict hit costs exactly one read and one pack stat. A cold page costs
// more.
void
page_locality()
{
    CHECK(engine_config_t{}.page_locality == page_locality_t::normal);
    CHECK(engine_config_t{}.page_cache_bytes == 0);
    c1_fixture_t    f;
    const auto      expected = reference_snapshots().front();
    counted_store_t calls(*f.store);
    using counts_t = std::pair<unsigned, unsigned>;
    counts_t warm{1, 1};
    auto     open = [&](page_locality_t loc, std::size_t slots, std::size_t bytes = 0,
                    page_validation_t v = page_validation_t::strict) {
        engine_config_t cfg;
        cfg.page_cache_max   = slots;
        cfg.page_cache_bytes = bytes;
        cfg.page_locality    = loc;
        cfg.page_validation  = v;
        auto reader          = session_t::open_commit(calls, f.c1, cfg).value();
        CHECK(reader->set_eoa(16384));
        return reader;
    };
    auto touch = [&](session_t &r, std::size_t pg) {
        const auto before_reads = calls.reads, before_stats = calls.pack_stats;
        check_bytes(r, pg * 4096, std::span(expected).subspan(pg * 4096, 64));
        return counts_t{calls.reads - before_reads, calls.pack_stats - before_stats};
    };
    auto is_warm = [&](session_t &r, std::size_t pg) { return touch(r, pg) == warm; };

    // Normal: capacity 2, page 2 collides with page 0 and evicts it. Page 1 stays.
    {
        auto r = open(page_locality_t::normal, 2);
        touch(*r, 0);
        touch(*r, 1);
        touch(*r, 2);
        CHECK(is_warm(*r, 1));
        CHECK(!is_warm(*r, 0));
    }
    // Prefix: the same scan does not displace the hot pages 0 and 1, and page 2 is never admitted.
    for (auto mode : {page_validation_t::strict, page_validation_t::reuse}) {
        warm   = mode == page_validation_t::reuse ? counts_t{0, 0} : counts_t{1, 1};
        auto r = open(page_locality_t::prefix, 2, 0, mode);
        touch(*r, 0);
        touch(*r, 1);
        for (int round = 0; round < 3; ++round) {
            const auto cold = touch(*r, 2);
            CHECK(cold.first > 1); // Scanned page is read again every time, not retained.
            CHECK(is_warm(*r, 0));
            CHECK(is_warm(*r, 1));
        }
    }
    warm = {1, 1};
    // Prefix: a lower page evicts the highest cached one, found by on-demand reads only.
    {
        auto r = open(page_locality_t::prefix, 2);
        touch(*r, 2);
        touch(*r, 1);
        CHECK(is_warm(*r, 2) && is_warm(*r, 1));
        touch(*r, 0); // Evicts page 2.
        CHECK(is_warm(*r, 0) && is_warm(*r, 1));
        CHECK(!is_warm(*r, 2));
    }
    // A cold run of pages 1 and 2 with room for one page keeps only the lower page.
    {
        auto r = open(page_locality_t::prefix, 1);
        check_bytes(*r, 4096, std::span(expected).subspan(4096, 2 * 4096));
        CHECK(is_warm(*r, 1));
        CHECK(!is_warm(*r, 2));
    }
    // Byte budget: 8192 bytes holds two 4096-byte pages, overriding page_cache_max. Zero bytes keeps max.
    {
        auto r = open(page_locality_t::prefix, 16, 8192);
        touch(*r, 0);
        touch(*r, 1);
        touch(*r, 2);
        CHECK(is_warm(*r, 0) && is_warm(*r, 1));
        CHECK(!is_warm(*r, 2));
        // A budget below one page retains nothing.
        auto tiny = open(page_locality_t::prefix, 16, 4095);
        touch(*tiny, 0);
        CHECK(!is_warm(*tiny, 0));
    }
    // Page contents are identical for every policy.
    for (auto loc : {page_locality_t::normal, page_locality_t::prefix}) {
        auto r = open(loc, 1);
        for (std::size_t pg : {2, 0, 1, 2, 1, 0})
            touch(*r, pg);
        check_bytes(*r, 0, std::span(expected).first(3 * 4096));
    }
}

// locality=adaptive: demanded pages are always admitted, unused prefetched pages (highest first) are evicted
// before any demand page, a validated demand hit promotes, and LRU decides once no unused prefetch remains.
// Cacheable logical pages of the fixture are 0 (pack A) and 1, 2 (pack B, consecutive).
void
page_adaptive()
{
    c1_fixture_t    f;
    const auto      expected = reference_snapshots().front();
    const auto      b_path   = pack_b(f);
    counted_store_t calls(*f.store);
    using counts_t = std::pair<unsigned, unsigned>;
    using stats_t  = std::vector<std::uint64_t>;

    auto open = [&](std::size_t slots, page_validation_t v) {
        engine_config_t cfg;
        cfg.page_cache_max  = slots;
        cfg.page_locality   = page_locality_t::adaptive;
        cfg.page_validation = v;
        auto reader         = session_t::open_commit(calls, f.c1, cfg).value();
        CHECK(reader->set_eoa(16384));
        return reader;
    };
    auto touch = [&](session_t &r, std::size_t pg) {
        const auto reads = calls.reads, stats = calls.pack_stats;
        check_bytes(r, pg * 4096, std::span(expected).subspan(pg * 4096, 64));
        return counts_t{calls.reads - reads, calls.pack_stats - stats};
    };
    // Whole pages [first, first + n) in one read, marked as prefetched or demanded.
    auto pages = [&](session_t &r, std::size_t first, std::size_t n, bool prefetch) {
        r.set_prefetching(prefetch);
        check_bytes(r, first * 4096, std::span(expected).subspan(first * 4096, n * 4096));
        r.set_prefetching(false);
    };
    auto snap = [](const session_t &r) {
        const auto s = r.read_stats();
        return stats_t{s.page_hits,     s.page_misses,     s.admissions,     s.evictions,
                       s.rejections,    s.invalidations,   s.prefetch_pages, s.prefetch_admitted,
                       s.prefetch_used, s.prefetch_unused, s.coalesced_runs, s.coalesced_pages};
    };
    auto resident = [](const session_t &r) {
        const auto s = r.read_stats();
        return s.admissions - s.evictions - s.invalidations;
    };

    // Everything except the warm check counters must be identical under strict and reuse.
    auto script = [&](page_validation_t mode) {
        const counts_t       warm    = mode == page_validation_t::reuse ? counts_t{0, 0} : counts_t{1, 1};
        auto                 is_warm = [&](session_t &r, std::size_t pg) { return touch(r, pg) == warm; };
        std::vector<stats_t> out;

        { // Unused prefetched pages go first, whatever their age. Page 2 is admitted above every cached page.
            auto r = open(2, mode);
            pages(*r, 0, 1, true);
            pages(*r, 1, 1, true);
            auto s = r->read_stats();
            CHECK(s.prefetch_pages == 2 && s.prefetch_admitted == 2 && s.prefetch_used == 0);
            CHECK(s.admissions == 2 && s.evictions == 0 && s.page_hits == 0 && s.page_misses == 0);
            CHECK(is_warm(*r, 0)); // The validated demand hit promotes page 0.
            s = r->read_stats();
            CHECK(s.prefetch_used == 1 && s.prefetch_unused == 1 && s.page_hits == 1);
            CHECK(!is_warm(*r, 2)); // Cold. Evicts the unused page 1, not the promoted page 0.
            s = r->read_stats();
            CHECK(s.admissions == 3 && s.evictions == 1 && s.rejections == 0 && s.page_misses == 1);
            CHECK(is_warm(*r, 0) && is_warm(*r, 2));
            CHECK(!is_warm(*r, 1));
            CHECK(r->read_stats().rejections == 0 && resident(*r) == 2);
            out.push_back(snap(*r));
        }
        { // No unused prefetch: LRU. A hit on page 0 spares it, so page 1 is the victim.
            auto r = open(2, mode);
            touch(*r, 0);
            touch(*r, 1);
            CHECK(is_warm(*r, 0));
            CHECK(!is_warm(*r, 2));
            const auto s = r->read_stats();
            CHECK(s.admissions == 3 && s.evictions == 1 && s.rejections == 0);
            CHECK(is_warm(*r, 0) && is_warm(*r, 2));
            CHECK(!is_warm(*r, 1));
            out.push_back(snap(*r));
        }
        { // Without the hit, page 0 is the least recently used one.
            auto r = open(2, mode);
            touch(*r, 0);
            touch(*r, 1);
            touch(*r, 2);
            CHECK(is_warm(*r, 1) && is_warm(*r, 2));
            CHECK(!is_warm(*r, 0));
            out.push_back(snap(*r));
        }
        { // An unused prefetched page is a victim before an older demand page.
            auto r = open(2, mode);
            touch(*r, 1);
            pages(*r, 0, 1, true);
            touch(*r, 2);
            CHECK(r->read_stats().evictions == 1 && r->read_stats().prefetch_used == 0);
            CHECK(is_warm(*r, 1) && is_warm(*r, 2));
            CHECK(!is_warm(*r, 0));
            out.push_back(snap(*r));
        }
        { // A coalesced prefetch run: the highest unused page is evicted first.
            auto r = open(2, mode);
            pages(*r, 1, 2, true);
            auto s = r->read_stats();
            CHECK(s.prefetch_pages == 2 && s.prefetch_admitted == 2 && s.coalesced_runs == 1 &&
                  s.coalesced_pages == 2);
            touch(*r, 0);
            CHECK(r->read_stats().evictions == 1);
            CHECK(is_warm(*r, 0) && is_warm(*r, 1));
            CHECK(r->read_stats().prefetch_used == 1);
            CHECK(!is_warm(*r, 2));
            out.push_back(snap(*r));
        }
        { // A coalesced warm demand run promotes its pages in order, so page 1 becomes the LRU one.
            auto r = open(2, mode);
            pages(*r, 1, 2, true);
            pages(*r, 1, 2, false);
            const auto s = r->read_stats();
            CHECK(s.prefetch_used == 2 && s.prefetch_unused == 0 && s.page_hits == 2 && s.page_misses == 0);
            CHECK(s.coalesced_runs == 2 && s.coalesced_pages == 4);
            touch(*r, 0);
            CHECK(is_warm(*r, 2) && is_warm(*r, 0));
            CHECK(!is_warm(*r, 1));
            out.push_back(snap(*r));
        }
        { // A cold demand run longer than the cache admits every page; the later page displaces the earlier.
            auto r = open(1, mode);
            pages(*r, 1, 2, false);
            const auto s = r->read_stats();
            CHECK(s.admissions == 2 && s.evictions == 1 && s.rejections == 0 && s.coalesced_runs == 1);
            CHECK(is_warm(*r, 2));
            CHECK(!is_warm(*r, 1));
            out.push_back(snap(*r));
        }
        for (std::size_t slots : {1, 2}) { // Retained pages never exceed the capacity.
            auto r = open(slots, mode);
            for (std::size_t pg : {2, 0, 1, 2, 1, 0, 0, 2}) {
                touch(*r, pg);
                CHECK(resident(*r) <= slots && r->read_stats().rejections == 0);
            }
            check_bytes(*r, 0, std::span(expected).first(3 * 4096));
            CHECK(resident(*r) <= slots);
            out.push_back(snap(*r));
        }
        { // A failed fill of pack B drops its unused prefetched page; the lists stay consistent afterwards.
            auto r = open(2, mode);
            pages(*r, 1, 1, true);
            touch(*r, 0);
            damage(b_path, errc_t::corrupt, 64 + 4096 + 7);
            failed_read(*r, 8192, errc_t::corrupt);
            CHECK(r->read_stats().invalidations == 1 && resident(*r) == 1);
            CHECK(is_warm(*r, 0));
            damage(b_path, errc_t::corrupt, 64 + 4096 + 7); // Undo the flip.
            touch(*r, 2);
            CHECK(!is_warm(*r, 1)); // Full cache, no unused page left: the LRU page 0 goes.
            const auto s = r->read_stats();
            CHECK(s.invalidations == 1 && s.evictions == 1 && resident(*r) == 2 && s.rejections == 0);
            check_bytes(*r, 0, std::span(expected).first(3 * 4096));
            out.push_back(snap(*r));
        }
        { // The same for a demand page that was invalidated.
            auto r = open(2, mode);
            touch(*r, 1);
            touch(*r, 0);
            damage(b_path, errc_t::corrupt, 64 + 4096 + 7);
            failed_read(*r, 8192, errc_t::corrupt);
            CHECK(r->read_stats().invalidations == 1 && resident(*r) == 1);
            damage(b_path, errc_t::corrupt, 64 + 4096 + 7);
            touch(*r, 1);
            touch(*r, 2);
            check_bytes(*r, 0, std::span(expected).first(3 * 4096));
            CHECK(resident(*r) == 2);
            out.push_back(snap(*r));
        }
        return out;
    };
    CHECK(script(page_validation_t::strict) == script(page_validation_t::reuse));

    // Normal and prefix are unchanged by the existence of adaptive: they keep their own eviction.
    for (auto loc : {page_locality_t::normal, page_locality_t::prefix}) {
        engine_config_t cfg;
        cfg.page_cache_max = 2;
        cfg.page_locality  = loc;
        auto r             = session_t::open_commit(calls, f.c1, cfg).value();
        CHECK(r->set_eoa(16384));
        check_bytes(*r, 0, std::span(expected).first(64));
        check_bytes(*r, 4096, std::span(expected).subspan(4096, 64));
        check_bytes(*r, 8192, std::span(expected).subspan(8192, 64));
        const auto s = r->read_stats();
        CHECK(s.admissions == (loc == page_locality_t::normal ? 3u : 2u) &&
              s.evictions == (loc == page_locality_t::normal ? 1u : 0u) &&
              s.rejections == (loc == page_locality_t::normal ? 0u : 1u));
    }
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
        shared_node_damage();
        shared_node_eviction();
        page_cache();
        page_validation();
        page_locality();
        page_adaptive();
    });
}
