#include "test_journal.hpp"
#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

struct empty_fixture_t {
    test_journal_t                 owner;
    scratch_dir_t                  dir{"engine_boundaries"};
    std::unique_ptr<local_store_t> store =
        local_store_t::open({dir.lineage_root(), dir.external_root()}).value();

    sha256_t
    genesis(std::uint8_t log2 = 12)
    {
        const auto result = create_genesis(*store, *owner.journal, {"main", log2, {}, {}});
        CHECK(result.status == publish_status_t::published);
        return result.commit_id;
    }
};

commit_t
publish_and_check(object_store_t &store, session_t &writer, const std::vector<std::byte> &expected,
                  std::uint64_t limit)
{
    CHECK(writer.eof() == expected.size() && writer.base_limit() == limit);
    check_bytes(writer, 0, expected);
    const auto result = writer.publish();
    CHECK(result.status == publish_status_t::published);
    check_reader(*session_t::open_branch_read(store, "main", {}).value(), result.commit_id, expected, limit);
    return read_commit(store, format_hex64(result.commit_id)).value();
}

// N1-N3: reject the entire range before touching a valid first page. N4: EOA is not EOF.
void
ranges()
{
    objstore_test::test_journal_t owner;
    base_fixture_t                f;
    counted_store_t               calls(*f.store);
    auto       writer   = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    auto       expected = t1_base();
    const auto reads    = calls.reads;
    const auto patch    = t1_write_payload(1, 8);
    auto       out      = patch;
    CHECK(writer->set_eoa(4096));
    check_error(writer->read(UINT64_MAX - 3, out), errc_t::invalid_argument, reason_t::overflow);
    CHECK(out == patch);
    check_error(writer->write(UINT64_MAX - 3, patch), errc_t::invalid_argument, reason_t::overflow);
    check_error(writer->write(4089, patch), errc_t::invalid_argument, reason_t::beyond_eoa);
    CHECK(writer->set_eoa(17000));
    CHECK(writer->read(17000, {}) && writer->write(17000, {}));
    check_error(writer->read(17001, {}), errc_t::invalid_argument, reason_t::beyond_eoa);
    check_error(writer->write(17001, {}), errc_t::invalid_argument, reason_t::beyond_eoa);
    CHECK(calls.reads == reads && !calls.writes() && !writer->sticky_error());
    CHECK(writer->eof() == 16384 && !writer->stats().dirty && !writer->stats().staged);
    check_bytes(*writer, 0, expected);

    CHECK(writer->set_eoa(5000) && writer->write(4999, std::span(patch).first(1)));
    CHECK(writer->eof() == 16384 && writer->set_eoa(16384));
    expected[4999] = patch[0];
    publish_and_check(*f.store, *writer, expected, 16384);
}

// N5: an engine-generated page would already have zero slack, so build the input with M1.
void
slack(bool extend_by_write)
{
    objstore_test::test_journal_t owner;
    empty_fixture_t               f;
    auto                          data = t1_write_payload(1, 4096);
    node_t                        leaf;
    leaf.slots[0] = {slot_kind_t::page, write_pack(*f.store, 12, data).value().id, 64};
    commit_t input;
    input.branch       = "main";
    input.op_id        = mint_id128().value();
    input.eof          = 100;
    input.height       = 1;
    input.root_node_id = write_node(*f.store, leaf).value().id;
    const auto id      = write_commit(*f.store, input).value().id;
    CHECK(fork_branch(*f.store, *owner.journal, id, "main").status == publish_status_t::published);
    counted_store_t calls(*f.store);
    auto            writer = session_t::open_branch_write(calls, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(200));
    const auto reads = calls.reads;
    check_bytes(*writer, 100, std::vector<std::byte>(100));
    CHECK(calls.reads == reads);
    data.resize(100);
    if (extend_by_write) {
        data.resize(4100);
        data.back() = std::byte{0xee};
        CHECK(writer->set_eoa(4100) && writer->write(4099, std::span(data).last(1)));
    }
    else {
        data.resize(4096);
        CHECK(writer->set_eoa(4096) && writer->truncate());
    }
    publish_and_check(*f.store, *writer, data, 0);
}

// N6, N8: validate public entry points as well as the pure address helpers.
void
config_and_empty()
{
    objstore_test::test_journal_t owner;
    empty_fixture_t               f;
    counted_store_t               calls(*f.store);
    for (std::uint8_t log2 : {4, 17, 64}) {
        const auto bad = create_genesis(calls, *owner.journal, {"main", log2, {}, {}});
        CHECK(bad.status == publish_status_t::refused && bad.error.reason == reason_t::bad_config);
        CHECK(bad.error.code == errc_t::invalid_argument && bad.head == ref_head_t{} &&
              is_all_zero(bad.commit_id));
    }
    CHECK(!calls.writes());
    const auto id    = f.genesis();
    const auto empty = read_commit(*f.store, format_hex64(id)).value();
    CHECK(empty.height == 0 && is_all_zero(empty.root_node_id) && !empty.base);
    check_reader(*session_t::open_commit(*f.store, id, {}).value(), id, {}, 0);
    check_error(session_t::open_branch_write(calls, *owner.journal, "main", {4163}), errc_t::invalid_argument,
                reason_t::bad_config);
    CHECK(session_t::open_branch_write(calls, *owner.journal, "main", {4164}));

    c1_fixture_t mapped;
    auto         writer = session_t::open_branch_write(*mapped.store, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(0) && writer->truncate());
    const auto trimmed = publish_and_check(*mapped.store, *writer, {}, 0);
    CHECK(trimmed.height == 0 && is_all_zero(trimmed.root_node_id) && trimmed.base_limit == 0);
}

// N7: reopen to put page 299 below the session mask but outside the root's domain.
void
beyond_tree()
{
    objstore_test::test_journal_t owner;
    empty_fixture_t               f;
    f.genesis(5);
    auto       writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    const auto page   = t1_write_payload(1, 32);
    CHECK(writer->set_eoa(9600) && writer->write(0, page) && writer->truncate());
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
    const auto snapshot = read_commit(*f.store, format_hex64(result.commit_id)).value();
    CHECK(snapshot.height == 1 && snapshot.page_log2 == 5 && snapshot.eof == 9600 && !snapshot.base);
    counted_store_t calls(*f.store);
    auto            reader = session_t::open_commit(calls, result.commit_id, {}).value();
    CHECK(reader->set_eoa(9600) && reader->stats().mask_from == 300);
    const auto reads = calls.reads;
    check_bytes(*reader, 299 * 32, std::vector<std::byte>(32));
    CHECK(calls.reads == reads);
    check_bytes(*reader, 0, page);
    CHECK(calls.reads > reads);
}

// N9: inspect actual put sizes, not the result of the capacity helper.
void
packing(engine_config_t cfg, std::size_t pages, const std::vector<std::size_t> &sizes)
{
    objstore_test::test_journal_t owner;
    empty_fixture_t               f;
    f.genesis();
    counted_store_t calls(*f.store);
    auto            writer = session_t::open_branch_write(calls, *owner.journal, "main", cfg).value();
    CHECK(writer->set_eoa(pages * 4096));
    for (auto i = pages; i > 0; --i)
        CHECK(writer->write((i - 1) * 4096, t1_write_payload(i, 4096)));
    CHECK(writer->stats().dirty == pages && writer->flush());
    CHECK(writer->stats().staged == pages && !writer->stats().dirty);
    CHECK(writer->flush() && calls.pack_sizes == sizes && calls.writes() == sizes.size());
    for (auto i : {std::size_t{1}, pages - 1, pages})
        check_bytes(*writer, (i - 1) * 4096, t1_write_payload(i, 4096));
}

// A late header rewrite can match the staged page even when that page differs from the parent.
void
staged_rewrite(map_policy_t policy)
{
    empty_fixture_t f;
    f.genesis();
    engine_config_t cfg;
    cfg.map_policy = policy;
    counted_store_t calls(*f.store);
    auto            writer   = session_t::open_branch_write(calls, *f.owner.journal, "main", cfg).value();
    auto            expected = t1_write_payload(1, 8192);
    CHECK(writer->set_eoa(expected.size()) && writer->write(0, expected) && writer->flush());
    CHECK(calls.packs == 1 && calls.refs == 0);

    // Warm the pack header. Comparing a patch should cost only the usual page resolution.
    const auto header = std::span(expected).first(48);
    check_bytes(*writer, 0, header);
    const auto before = calls.reads;
    check_bytes(*writer, 0, header);
    const auto reads = calls.reads - before;
    CHECK(reads > 0);
    CHECK(writer->write(0, header));
    CHECK(calls.reads == before + 2 * reads);
    CHECK(writer->stats().staged == 2 && !writer->stats().dirty);
    CHECK(writer->flush() && calls.writes() == 1 && writer->stats().packs_uploaded == 1);

    // A single write matches the first page but changes the last byte of the second piece.
    // Repeating an unchanged prefix of the dirty page must not discard that change.
    expected[4111] ^= std::byte{1};
    CHECK(writer->write(4080, std::span(expected).subspan(4080, 32)));
    CHECK(writer->write(4096, std::span(expected).subspan(4096, 8)));
    CHECK(writer->stats().staged == 1 && writer->stats().dirty == 1);
    CHECK(writer->flush() && calls.packs == 2 && calls.pack_sizes.back() == 4164);
    CHECK(writer->write(4096, std::span(expected).subspan(4096, 16)));
    publish_and_check(*f.store, *writer, expected, 0);
    CHECK(calls.packs == 2 && calls.refs == 1);

    // The same bytes in a new transaction are inherited, not staged.
    writer = session_t::open_branch_write(calls, *f.owner.journal, "main", cfg).value();
    CHECK(writer->set_eoa(expected.size()) && writer->write(0, header));
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    // Experiment: the identical patch stays dirty until flush, which drops it and keeps the inherited page.
    constexpr std::size_t reuse_packs = 0;
#else
    constexpr std::size_t reuse_packs = 1;
#endif
    CHECK(writer->stats().dirty == 1 && writer->flush() && calls.packs == 2 + reuse_packs);
    const auto full = calls.reads;
    expected[0] ^= std::byte{1};
    CHECK(writer->write(0, std::span(expected).first(4096)) && calls.reads == full);
    publish_and_check(*f.store, *writer, expected, 0);
    CHECK(calls.packs == 3 + reuse_packs);
}

// Damage outside the matching patch must still fail resolution of the second page.
void
staged_rewrite_error()
{
    empty_fixture_t f;
    f.genesis();
    struct damaged_store_t : counted_store_t {
        using counted_store_t::counted_store_t;
        bool damage = false;

        result_t<void>
        get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                            std::span<std::byte> out) override
        {
            auto result = counted_store_t::get_immutable_range(kind, id, offset, out);
            if (result && damage && kind == immutable_kind_t::pack && offset == k_pack_header_bytes + 4096)
                out.back() ^= std::byte{1};
            return result;
        }
    } calls(*f.store);
    auto       writer = session_t::open_branch_write(calls, *f.owner.journal, "main", {}).value();
    const auto data   = t1_write_payload(1, 8192);
    CHECK(writer->set_eoa(data.size()) && writer->write(0, data) && writer->flush());
    auto patch = t1_write_payload(1, 32);
    std::ranges::copy(std::span(data).subspan(4096, 16), patch.begin() + 16);
    calls.damage = true;
    check_error(writer->write(4080, patch), errc_t::corrupt);
    CHECK(writer->stats().staged == 2 && !writer->stats().dirty && writer->eof() == data.size());
    calls.damage = false;
    check_bytes(*writer, 0, data);
    CHECK(writer->write(0, std::span(data).first(48)) && writer->flush());
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::refused && result.error.reason == reason_t::sticky_error);
    CHECK(result.error.code == errc_t::corrupt && calls.writes() == 1);
}

void
staged_eof()
{
    empty_fixture_t f;
    f.genesis();
    auto writer   = session_t::open_branch_write(*f.store, *f.owner.journal, "main", {}).value();
    auto expected = t1_write_payload(1, 200);
    CHECK(writer->set_eoa(200) && writer->write(0, expected) && writer->flush());
    CHECK(writer->set_eoa(100) && writer->write(90, std::span(expected).subspan(90, 10)));
    CHECK(writer->eof() == 200 && writer->stats().staged == 1);
    CHECK(writer->truncate() && writer->stats().dirty == 1 && writer->flush());
    expected.resize(100);
    expected.resize(200);
    CHECK(writer->set_eoa(200) && writer->write(199, std::span(expected).last(1)));
    CHECK(writer->eof() == 200 && writer->stats().dirty == 1);
    publish_and_check(*f.store, *writer, expected, 0);
}

// Parent reuse: with OBJSTORE_EXPERIMENTAL_PARENT_REUSE a dirty page that is byte-identical to its
// verified native parent page at flush keeps the parent mapping. Without it, it is packed as before.
void
parent_reuse(map_policy_t policy)
{
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    constexpr std::size_t same = 0;
#else
    constexpr std::size_t same = 1;
#endif
    empty_fixture_t f;
    f.genesis();
    engine_config_t cfg;
    cfg.map_policy = policy;
    // Three pages, the last one partial: EOF is 8192 + 100.
    auto     expected = t1_write_payload(1, 8192 + 100);
    commit_t parent;
    {
        auto writer = session_t::open_branch_write(*f.store, *f.owner.journal, "main", cfg).value();
        CHECK(writer->set_eoa(expected.size()) && writer->write(0, expected));
        parent = publish_and_check(*f.store, *writer, expected, 0);
    }
    counted_store_t calls(*f.store);
    auto            writer = session_t::open_branch_write(calls, *f.owner.journal, "main", cfg).value();
    CHECK(writer->set_eoa(expected.size()));

    // Repeated partial writes to one page: the page is read once, edits stay in the dirty page.
    const auto other = t1_write_payload(2, 64);
    const auto page0 = std::vector<std::byte>(expected.begin(), expected.begin() + 4096);
    CHECK(writer->write(10, std::span(expected).subspan(10, 20)));
    const auto reads = calls.reads;
    CHECK(writer->write(100, std::span(other).first(8)));
    CHECK(writer->write(200, std::span(other).subspan(8, 8)));
    CHECK(writer->write(100, std::span(expected).subspan(100, 8)));
    CHECK(writer->write(200, std::span(expected).subspan(200, 8)));
    CHECK(calls.reads == reads && writer->stats().dirty == 1 && !writer->stats().staged);
    check_bytes(*writer, 0, expected);
    // Changed and restored: flush finds the original bytes and packs nothing.
    CHECK(writer->flush());
    CHECK(writer->stats().dirty == 0 && writer->stats().staged == same &&
          writer->stats().packs_uploaded == same);

    // Spanning two inherited pages, an identical patch, and an identical patch on the EOF page.
    CHECK(writer->write(4090, std::span(expected).subspan(4090, 12)));
    CHECK(writer->write(8200, std::span(expected).subspan(8200, 10)));
    CHECK(writer->stats().dirty >= 2);
    CHECK(writer->flush());
    // The EOF page is never reused, because bytes past EOF are hidden slack.
    CHECK(writer->stats().dirty == 0 && writer->stats().staged >= 1);
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    CHECK(writer->stats().staged == 1);
#endif
    check_bytes(*writer, 0, expected);

    // A differing final write sticks, also after an earlier change was restored in the same page.
    auto changed = expected;
    changed[4100] ^= std::byte{1};
    changed[20] ^= std::byte{1};
    CHECK(writer->write(4090, std::span(changed).subspan(4090, 20)));
    CHECK(writer->write(10, std::span(changed).subspan(10, 20)));
    CHECK(writer->write(5, std::span(other).first(4)));
    CHECK(writer->write(5, std::span(changed).subspan(5, 4)));
    check_bytes(*writer, 0, changed);
    const auto child = publish_and_check(*f.store, *writer, changed, 0);
    CHECK(child.root_node_id != parent.root_node_id);
}

// All edits restored before publish: publish uploads no pack and maps the parent pages. The EOF page is
// excluded from reuse, so it is not touched here.
void
parent_reuse_published()
{
    empty_fixture_t f;
    f.genesis();
    auto     expected = t1_write_payload(1, 8192);
    commit_t parent;
    {
        auto writer = session_t::open_branch_write(*f.store, *f.owner.journal, "main", {}).value();
        CHECK(writer->set_eoa(expected.size()) && writer->write(0, expected));
        parent = publish_and_check(*f.store, *writer, expected, 0);
    }
    counted_store_t calls(*f.store);
    auto            writer = session_t::open_branch_write(calls, *f.owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(expected.size()));
    const auto flip = t1_write_payload(5, 16);
    CHECK(writer->write(4096 + 7, flip));
    CHECK(writer->write(4096 + 7, std::span(expected).subspan(4096 + 7, 16)));
    CHECK(writer->write(3, std::span(expected).subspan(3, 16)));
    const auto result = writer->publish();
    CHECK(result.status == publish_status_t::published);
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    CHECK(writer->stats().packs_uploaded == 0);
    const auto child = read_commit(*f.store, format_hex64(result.commit_id)).value();
    CHECK(child.root_node_id == parent.root_node_id);
#else
    CHECK(writer->stats().packs_uploaded == 1);
#endif
    check_reader(*session_t::open_branch_read(*f.store, "main", {}).value(), result.commit_id, expected, 0);
}

// A masked page below the new EOF starts from zeros, so zeros never match the discarded parent bytes.
void
parent_reuse_masked()
{
    empty_fixture_t f;
    f.genesis();
    auto expected = t1_write_payload(1, 8192);
    {
        auto writer = session_t::open_branch_write(*f.store, *f.owner.journal, "main", {}).value();
        CHECK(writer->set_eoa(expected.size()) && writer->write(0, expected));
        publish_and_check(*f.store, *writer, expected, 0);
    }
    auto writer = session_t::open_branch_write(*f.store, *f.owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(100) && writer->truncate());
    CHECK(writer->set_eoa(8192));
    // Page 1 is masked. The patch equals the discarded parent bytes, but the rest of the page is zero.
    CHECK(writer->write(5000, std::span(expected).subspan(5000, 16)));
    CHECK(writer->stats().dirty >= 2 && writer->eof() == 5016);
    std::vector<std::byte> actual(920);
    CHECK(writer->read(4096, actual));
    for (std::size_t i = 0; i < 904; ++i)
        CHECK(actual[i] == std::byte{0});
    CHECK(std::ranges::equal(std::span(actual).subspan(904, 16), std::span(expected).subspan(5000, 16)));
}

// Damage to the inherited page fails the write whether or not its bytes would have matched.
void
parent_reuse_error()
{
    empty_fixture_t f;
    f.genesis();
    auto data = t1_write_payload(1, 8192);
    {
        auto writer = session_t::open_branch_write(*f.store, *f.owner.journal, "main", {}).value();
        CHECK(writer->set_eoa(data.size()) && writer->write(0, data));
        publish_and_check(*f.store, *writer, data, 0);
    }
    struct damaged_store_t : counted_store_t {
        using counted_store_t::counted_store_t;
        bool damage = false;

        result_t<void>
        get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                            std::span<std::byte> out) override
        {
            auto result = counted_store_t::get_immutable_range(kind, id, offset, out);
            if (result && damage && kind == immutable_kind_t::pack && !out.empty())
                out.back() ^= std::byte{1};
            return result;
        }
    } calls(*f.store);
    auto writer = session_t::open_branch_write(calls, *f.owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(data.size()));
    calls.damage = true;
    check_error(writer->write(10, std::span(data).subspan(10, 20)), errc_t::corrupt);
    CHECK(!writer->stats().dirty && !writer->stats().staged && writer->sticky_error());
}

// N11: the cutoff, not a materialized boundary page, must keep the suffix zero.
void
base_cutoff()
{
    objstore_test::test_journal_t owner;
    base_fixture_t                f;
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(5000) && writer->truncate());
    CHECK(writer->set_eoa(16384) && writer->truncate());
    CHECK(!writer->stats().dirty && !writer->stats().staged);
    auto expected = t1_base();
    std::fill(expected.begin() + 5000, expected.end(), std::byte{});
    const auto child = publish_and_check(*f.store, *writer, expected, 5000);
    CHECK(child.height == 0 && is_all_zero(child.root_node_id) && child.base_limit == 5000);
}

// N12: inherit C1's nonzero bytes at 9000, mask them, then trim a staged replacement in that page.
void
masked_rewrite()
{
    objstore_test::test_journal_t owner;
    c1_fixture_t                  f;
    auto writer = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(8192) && writer->truncate());
    CHECK(writer->set_eoa(16384) && writer->truncate());
    auto expected = reference_snapshots().front();
    std::fill(expected.begin() + 8192, expected.end(), std::byte{});
    const auto patch = t1_write_payload(3, 32);
    CHECK(writer->write(9020, patch) && writer->flush());
    std::ranges::copy(patch, expected.begin() + 9020);
    CHECK(writer->stats().staged == 1 && writer->stats().mask_from == 2);
    check_bytes(*writer, 0, expected);

    // Overwrite the middle of the staged patch. Both original ends must survive until shrink.
    const auto overlap = t1_write_payload(4, 16);
    CHECK(writer->write(9026, overlap));
    std::ranges::copy(overlap, expected.begin() + 9026);
    CHECK(writer->stats().dirty == 1 && !writer->stats().staged);
    check_bytes(*writer, 0, expected);
    CHECK(writer->flush() && writer->stats().staged == 1);
    check_bytes(*writer, 0, expected);
    CHECK(writer->set_eoa(9030) && writer->truncate());
    CHECK(writer->stats().dirty == 1 && !writer->stats().staged);
    std::fill(expected.begin() + 9030, expected.end(), std::byte{});
    CHECK(writer->set_eoa(16384) && writer->truncate());
    check_bytes(*writer, 0, expected);
    CHECK(writer->flush() && writer->stats().staged == 1 && writer->stats().packs_uploaded == 3);
    publish_and_check(*f.store, *writer, expected, 5000);
}

} // namespace

int
main()
{
    return run_test_main([] {
        ranges();
        slack(false);
        slack(true);
        config_and_empty();
        beyond_tree();
        packing({12364}, 7, {12364, 12364, 4164});
        packing({}, 4091, {16773164});
        packing({}, 4092, {16773164, 4164});
        staged_rewrite(map_policy_t::fixed);
        staged_rewrite(map_policy_t::scoped_adaptive);
        staged_rewrite_error();
        staged_eof();
        parent_reuse(map_policy_t::fixed);
        parent_reuse(map_policy_t::scoped_adaptive);
        parent_reuse_published();
        parent_reuse_masked();
        parent_reuse_error();
        base_cutoff();
        masked_rewrite();
    });
}
