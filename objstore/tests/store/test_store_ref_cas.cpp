#include <algorithm>
#include <filesystem>
#include <string>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using objstore_test::scratch_dir_t;
namespace fs = std::filesystem;

bool
lost(const write_ref_result_t &result)
{
    return result.outcome == cas_outcome_t::lost && result.err == errc_t::precondition_failed &&
           result.version_token.empty();
}

bool
invalid(const write_ref_result_t &result)
{
    return result.outcome == cas_outcome_t::failed_pre_cas && result.err == errc_t::invalid_argument &&
           result.version_token.empty();
}

loaded_ref_t
check_ref(object_store_t &store, std::string_view branch, const write_ref_result_t &written)
{
    CHECK(written.outcome == cas_outcome_t::ok && written.err == errc_t::ok);
    CHECK(!written.version_token.empty());
    const auto loaded = read_ref(store, branch).value();
    CHECK(loaded.head == written.attempted_head);
    CHECK(loaded.version_token == written.version_token);
    CHECK(!is_all_zero(loaded.head.generation) && !is_all_zero(loaded.head.incarnation));
    return loaded;
}

void
test_lifecycle(object_store_t &store, const std::string &branch)
{
    commit_t commit;
    commit.branch    = branch;
    commit.op_id     = mint_id128().value();
    const auto root  = write_commit(store, commit).value();
    commit.parent_id = root.id;
    commit.op_id     = mint_id128().value();
    const auto child = write_commit(store, commit).value();

    const auto created = create_ref(store, branch, root.id);
    const auto prior   = check_ref(store, branch, created);
    CHECK(prior.head.tip_commit_id == root.id);
    CHECK(read_commit(store, format_hex64(prior.head.tip_commit_id)).value().branch == branch);
    const auto duplicate = create_ref(store, branch, child.id);
    CHECK(lost(duplicate));
    CHECK(duplicate.attempted_head.tip_commit_id == child.id);
    check_ref(store, branch, created);

    const auto advanced = advance_ref(store, branch, prior, child.id);
    const auto current  = check_ref(store, branch, advanced);
    CHECK(current.version_token != prior.version_token);
    CHECK(current.head.incarnation == prior.head.incarnation);
    CHECK(current.head.generation != prior.head.generation);
    CHECK(current.head.tip_commit_id == child.id);
    const auto loaded = read_commit(store, format_hex64(current.head.tip_commit_id)).value();
    CHECK(loaded.branch == branch && loaded.parent_id == root.id && loaded.op_id == commit.op_id);
    const auto stale = advance_ref(store, branch, prior, root.id);
    CHECK(lost(stale));
    CHECK(stale.attempted_head.tip_commit_id == root.id);
    CHECK(stale.attempted_head.incarnation == prior.head.incarnation);
    CHECK(stale.attempted_head.generation != prior.head.generation);
    check_ref(store, branch, advanced);

    auto bad             = current;
    bad.head.incarnation = {};
    CHECK(invalid(advance_ref(store, branch, bad, root.id)));
    bad = current;
    bad.version_token.clear();
    CHECK(invalid(advance_ref(store, branch, bad, root.id)));
    const std::string too_long(256, 'b');
    commit.branch              = too_long;
    const auto rejected_commit = write_commit(store, commit);
    CHECK(!rejected_commit && rejected_commit.error().code == errc_t::invalid_argument);
    CHECK(invalid(create_ref(store, too_long, root.id)));
    CHECK(invalid(advance_ref(store, too_long, current, root.id)));
    const auto rejected = read_ref(store, too_long);
    CHECK(!rejected && rejected.error().code == errc_t::invalid_argument);

    // Identical bytes must retire the token just as a changed head would.
    const auto raw = store.get_ref(branch).value();
    CHECK(raw.body.size() == k_ref_encoded_size && raw.version_token == current.version_token);
    const auto rewrite = store.put_ref(branch, raw.body, if_match_t{current.version_token});
    CHECK(rewrite.outcome == cas_outcome_t::ok && rewrite.err == errc_t::ok);
    CHECK(!rewrite.version_token.empty() && rewrite.version_token != prior.version_token &&
          rewrite.version_token != current.version_token);
    CHECK(lost(advance_ref(store, branch, current, root.id)));
    const auto reread = read_ref(store, branch).value();
    CHECK(reread.head == current.head && reread.version_token == rewrite.version_token);
}

void
test_bad_refs(object_store_t &store, const fs::path &refs)
{
    const auto valid = encode_ref({sha256_t{1}, id128_t{2}, id128_t{3}}).value();
    auto       put   = [&](std::string_view branch, std::span<const std::byte> bytes) {
        const auto result = store.put_ref(branch, bytes, if_none_match_star_t{});
        CHECK(result.outcome == cas_outcome_t::ok && result.err == errc_t::ok);
    };
    auto expect = [&](std::string_view branch, errc_t code) {
        const auto result = read_ref(store, branch);
        CHECK(!result && result.error().code == code);
    };
    expect("missing", errc_t::not_found);
    // Bind the token to a short body, so the backend accepts it and the codec sees the truncation.
    for (const auto size : {1, 79}) {
        const auto name = "short" + std::to_string(size);
        put(name, std::span(valid).first(size));
        expect(name, errc_t::short_object);
    }
    put("truncated", valid);
    fs::resize_file(refs / "truncated", 79);
    expect("truncated", errc_t::corrupt);
    put("oversized", valid);
    fs::resize_file(refs / "oversized", 81);
    expect("oversized", errc_t::corrupt);

    auto bad_crc = valid;
    bad_crc[12] ^= std::byte{1};
    put("bad_crc", bad_crc);
    expect("bad_crc", errc_t::corrupt);
    for (const auto offset : {44, 60}) {
        auto bytes = valid;
        std::fill_n(bytes.begin() + offset, 16, std::byte{});
        const auto crc = crc32c(std::span(bytes).first(76));
        for (unsigned i = 0; i < 4; ++i)
            bytes[76 + i] = static_cast<std::byte>(crc >> (8 * i));
        const auto name = offset == 44 ? "zero_generation" : "zero_incarnation";
        put(name, bytes);
        expect(name, errc_t::corrupt);
    }
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        const scratch_dir_t dir("ref_cas");
        auto                store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
        test_lifecycle(*store, "main");
        test_lifecycle(*store, std::string(255, 'b'));
        test_bad_refs(*store, dir.lineage_root() / "refs");
    });
}
