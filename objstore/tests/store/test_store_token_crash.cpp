#include <filesystem>

#include <fcntl.h>
#include <unistd.h>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using objstore_test::scratch_dir_t;
namespace fs = std::filesystem;

loaded_ref_t
check_success(object_store_t &store, const write_ref_result_t &result)
{
    CHECK(result.outcome == cas_outcome_t::ok && result.err == errc_t::ok);
    CHECK(!result.version_token.empty());
    const auto loaded = read_ref(store, "main").value();
    CHECK(loaded.head == result.attempted_head && loaded.version_token == result.version_token);
    return loaded;
}

void
replace_head(const fs::path &root, const ref_head_t &head)
{
    // Install a new inode while leaving the old, structurally valid token record in place.
    const auto staged = root / ".tmp/replacement";
    const auto bytes  = encode_ref(head).value();
    const int  fd     = ::open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    const auto n = ::write(fd, bytes.data(), bytes.size());
    CHECK(::close(fd) == 0);
    CHECK(n == static_cast<ssize_t>(bytes.size()));
    fs::rename(staged, root / "refs/main");
}

enum class recovery_t { missing_binding, changed_head, identical_head };

void
test_recovery(recovery_t scenario)
{
    const scratch_dir_t dir("token_recovery");
    const auto          root  = dir.lineage_root();
    auto                store = local_store_t::open({root, dir.external_root()}).value();
    const auto          first = check_success(*store, create_ref(*store, "main", sha256_t{1}));
    const auto          prior = check_success(*store, advance_ref(*store, "main", first, sha256_t{2}));
    CHECK(first.version_token != prior.version_token);

    auto expected = prior.head;
    if (scenario == recovery_t::missing_binding)
        CHECK(fs::remove(root / ".meta/tokens/main"));
    else {
        if (scenario == recovery_t::changed_head) {
            expected.tip_commit_id = sha256_t{3};
            expected.generation    = mint_id128().value();
        }
        replace_head(root, expected);
    }

    const auto repaired = read_ref(*store, "main").value();
    CHECK(repaired.head == expected);
    CHECK(!repaired.version_token.empty() && repaired.version_token != first.version_token &&
          repaired.version_token != prior.version_token);
    const auto stale = advance_ref(*store, "main", prior, sha256_t{4});
    CHECK(stale.outcome == cas_outcome_t::lost && stale.err == errc_t::precondition_failed);
    CHECK(stale.version_token.empty());
    const auto next = check_success(*store, advance_ref(*store, "main", repaired, sha256_t{5}));
    CHECK(next.version_token != repaired.version_token && next.head.tip_commit_id == sha256_t{5});
}

bool
failed_corrupt(const write_ref_result_t &result)
{
    return result.outcome == cas_outcome_t::failed_pre_cas && result.err == errc_t::corrupt &&
           result.version_token.empty();
}

void
test_missing_counter(bool remove_meta)
{
    const scratch_dir_t dir(remove_meta ? "missing_meta" : "missing_counter");
    const auto          root  = dir.lineage_root();
    const auto          meta  = root / ".meta";
    auto                store = local_store_t::open({root, dir.external_root()}).value();
    commit_t            commit;
    commit.branch    = "main";
    commit.op_id     = mint_id128().value();
    const auto tip   = write_commit(*store, commit).value();
    const auto prior = check_success(*store, create_ref(*store, "main", tip.id));
    CHECK(fs::remove(meta / "token_seq"));
    if (remove_meta) {
        CHECK(fs::remove(meta / "tokens/main"));
        CHECK(fs::remove(meta / "tokens"));
        CHECK(fs::remove(meta));
    }
    const auto read = read_ref(*store, "main");
    CHECK(!read && read.error().code == errc_t::corrupt);
    CHECK(failed_corrupt(advance_ref(*store, "main", prior, tip.id)));
    CHECK(failed_corrupt(create_ref(*store, "new", tip.id)));
    CHECK(!fs::exists(meta / "token_seq"));
    store.reset();
    for (bool create : {false, true}) {
        const auto reopened = local_store_t::open({root, dir.external_root(), create});
        CHECK(!reopened && reopened.error().code == errc_t::corrupt);
        CHECK(!fs::exists(meta / "token_seq"));
    }
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_recovery(recovery_t::missing_binding);
        test_recovery(recovery_t::changed_head);
        test_recovery(recovery_t::identical_head);
        test_missing_counter(false);
        test_missing_counter(true);
    });
}
