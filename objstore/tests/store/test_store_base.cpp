#include <algorithm>
#include <array>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using objstore_test::scratch_dir_t;
namespace fs   = std::filesystem;
using output_t = std::array<std::byte, 64>;

std::vector<std::byte>
pattern(std::size_t size)
{
    std::vector<std::byte> data(size);
    for (std::size_t i = 0; i < size; ++i)
        data[i] = static_cast<std::byte>(i % 251);
    return data;
}

bool
same_state(const base_verify_state_t &a, const base_verify_state_t &b)
{
    return a.digest_verified == b.digest_verified && a.key == b.key && a.version == b.version &&
           a.size == b.size && a.sha256 == b.sha256 && a.store == b.store;
}

void
expect_error(object_store_t &store, const commit_base_binding_t &binding, std::uint64_t offset,
             base_verify_t verify, errc_t code, base_verify_state_t &state)
{
    output_t out;
    out.fill(std::byte{0xa5});
    const auto before = out;
    const auto result = read_base_range(store, binding, offset, out, verify, &state);
    CHECK(!result && result.error().code == code);
    CHECK(out == before);
}

void
write_at(const fs::path &path, std::span<const std::byte> data, off_t offset, int flags = 0)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | flags, 0600);
    CHECK(fd >= 0);
    const auto n = ::pwrite(fd, data.data(), data.size(), offset);
    CHECK(::close(fd) == 0);
    CHECK(n == static_cast<ssize_t>(data.size()));
}

struct local_base_t {
    scratch_dir_t                  dir{"base"};
    std::unique_ptr<local_store_t> store =
        local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    const std::vector<std::byte> data = pattern(16'384);
    commit_base_binding_t        binding{"base.bin", {}, data.size(), sha256(data).value()};
    const fs::path               path = dir.external_root() / binding.key;
    base_verify_state_t          state;

    explicit local_base_t(bool create = true)
    {
        if (create)
            write_at(path, data, 0, O_CREAT | O_EXCL);
    }

    void
    mutate() const
    {
        const std::array changed{data[12'000] ^ std::byte{1}};
        write_at(path, changed, 12'000);
    }

    void
    succeeds(base_verify_t verify, std::size_t offset = 0)
    {
        output_t out;
        CHECK(read_base_range(*store, binding, offset, out, verify, &state));
        CHECK(std::ranges::equal(out, std::span(data).subspan(offset, out.size())));
        CHECK(same_state(state, {}));
    }

    void
    fails(base_verify_t verify, errc_t code, std::uint64_t offset = 0)
    {
        const auto before = state;
        expect_error(*store, binding, offset, verify, code, state);
        CHECK(same_state(state, before));
    }
};

void
test_bounds(base_verify_t verify)
{
    {
        local_base_t f(false);
        f.fails(verify, errc_t::not_found);
    }
    {
        local_base_t f;
        f.succeeds(verify);
        CHECK(fs::remove(f.path));
        f.fails(verify, errc_t::not_found);
    }
    {
        local_base_t f;
        f.succeeds(verify);
        fs::resize_file(f.path, f.binding.size - 1);
        f.fails(verify, errc_t::short_object);
    }
    {
        local_base_t f;
        f.succeeds(verify);
        fs::resize_file(f.path, f.binding.size + 1);
        f.fails(verify, errc_t::corrupt);
    }
    {
        local_base_t f;
        f.succeeds(verify, f.binding.size - 64);
        f.fails(verify, errc_t::short_object, f.binding.size - 63);
    }
    {
        local_base_t f;
        f.binding.version = "v1";
        f.fails(verify, errc_t::unsupported);
    }
    {
        local_base_t f(false);
        f.binding.key = "../invalid";
        f.fails(verify, errc_t::invalid_argument);
    }
    {
        local_base_t f(false);
        f.binding.sha256 = sha256_t{};
        f.fails(verify, errc_t::invalid_argument);
    }
    {
        local_base_t f(false);
        f.fails(verify, errc_t::invalid_argument, std::numeric_limits<std::uint64_t>::max() - 63);
    }
}

void
test_local_verification()
{
    local_base_t f;
    f.succeeds(base_verify_t::on);
    f.mutate();
    f.succeeds(base_verify_t::off);
    base_verify_state_t fresh;
    expect_error(*f.store, f.binding, 0, base_verify_t::on, errc_t::corrupt, fresh);
    CHECK(same_state(fresh, {}));
}

void
test_seeded_local_state()
{
    local_base_t f;
    f.state = {true, f.binding.key, f.binding.version, f.binding.size, *f.binding.sha256};
    f.mutate();
    f.fails(base_verify_t::on, errc_t::corrupt);
}

void
test_no_digest()
{
    local_base_t f;
    f.binding.sha256.reset();
    f.succeeds(base_verify_t::on);
    fs::resize_file(f.path, f.binding.size - 1);
    f.fails(base_verify_t::on, errc_t::short_object);
}

// Expose range boundaries and immutable snapshots that local_store_t cannot provide.
struct external_store_t final : object_store_t {
    static constexpr std::size_t chunk = 256 * 1024;
    std::vector<std::byte>       data  = pattern(chunk + 47);
    commit_base_binding_t        binding{"key", "version", data.size(), sha256(data).value()};
    std::size_t                  stats             = 0;
    bool                         wrong_version     = false;
    bool                         supports_versions = true;
    std::vector<std::pair<std::uint64_t, std::size_t>> reads;
    std::size_t                                        fail_read = 0;
    std::vector<ref_head_t>                            ref_attempts;

    store_capabilities_t
    capabilities() const noexcept override
    {
        return {.writable_refs              = true,
                .non_reusable_tokens        = true,
                .supports_external_versions = supports_versions};
    }

    result_t<object_meta_t>
    stat_external(const external_ref_t &ext) override
    {
        CHECK(ext.key == binding.key && ext.version == binding.version);
        ++stats;
        return object_meta_t{data.size(), wrong_version ? "other" : ext.version};
    }

    result_t<void>
    get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out) override
    {
        CHECK(ext.key == binding.key && ext.version == binding.version);
        CHECK(offset <= data.size() && out.size() <= data.size() - offset);
        reads.emplace_back(offset, out.size());
        std::ranges::copy(std::span(data).subspan(offset, out.size()), out.begin());
        if (reads.size() == fail_read)
            return std::unexpected(objstore::error_t{errc_t::io_error, "range failed after copying"});
        // A second read of these unversioned bytes would return different data.
        if (ext.version.empty())
            std::ranges::fill(std::span(data).subspan(offset, out.size()), std::byte{0xff});
        return {};
    }

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t, std::string_view, std::span<const std::byte>) override
    {
        throw std::logic_error("unexpected put_immutable");
    }
    result_t<object_meta_t>
    stat_immutable(immutable_kind_t, std::string_view) override
    {
        throw std::logic_error("unexpected stat_immutable");
    }
    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t, std::string_view, std::uint64_t) override
    {
        throw std::logic_error("unexpected get_immutable");
    }
    result_t<void>
    get_immutable_range(immutable_kind_t, std::string_view, std::uint64_t, std::span<std::byte>) override
    {
        throw std::logic_error("unexpected get_immutable_range");
    }
    result_t<ref_object_t>
    get_ref(std::string_view) override
    {
        throw std::logic_error("unexpected get_ref");
    }
    put_ref_result_t
    put_ref(std::string_view branch, std::span<const std::byte> body, const ref_condition_t &) override
    {
        CHECK(branch == "main");
        ref_attempts.push_back(decode_ref(body).value());
        return {cas_outcome_t::unknown, errc_t::uncertain, {}, "outcome unknown"};
    }
};

void
test_uncertain_ref_writes()
{
    external_store_t store;
    auto             check = [&](const write_ref_result_t &result, const sha256_t &tip) {
        CHECK(store.ref_attempts.size() == 1);
        CHECK(result.outcome == cas_outcome_t::unknown && result.err == errc_t::uncertain);
        CHECK(result.version_token.empty());
        CHECK(result.attempted_head == store.ref_attempts.front());
        CHECK(result.attempted_head.tip_commit_id == tip);
    };
    check(create_ref(store, "main", sha256_t{1}), sha256_t{1});
    store.ref_attempts.clear();
    const loaded_ref_t prior{{sha256_t{2}, id128_t{3}, id128_t{4}}, "prior"};
    const auto         advanced = advance_ref(store, "main", prior, sha256_t{5});
    check(advanced, sha256_t{5});
    CHECK(advanced.attempted_head.incarnation == prior.head.incarnation);
    CHECK(advanced.attempted_head.generation != prior.head.generation);
}

void
test_range_only()
{
    external_store_t store;
    output_t         out;
    CHECK(read_base_range(store, store.binding, 17, out));
    CHECK(store.stats == 1 && store.reads.size() == 1);
    CHECK(store.reads.back().first == 17 && store.reads.back().second == out.size());
    CHECK(std::ranges::equal(out, std::span(store.data).subspan(17, out.size())));

    base_verify_state_t state;
    store.binding.sha256.reset();
    CHECK(read_base_range(store, store.binding, 31, out, base_verify_t::on, &state));
    CHECK(store.stats == 2 && store.reads.size() == 2 && same_state(state, {}));
    CHECK(store.reads.back().first == 31 && store.reads.back().second == out.size());
    CHECK(std::ranges::equal(out, std::span(store.data).subspan(31, out.size())));
}

void
test_single_stream()
{
    external_store_t store;
    store.binding.version.clear();
    base_verify_state_t state{true, store.binding.key, {}, store.binding.size, *store.binding.sha256};
    const auto          before = state;
    const auto          data   = store.data;
    output_t            out;
    const auto          offset = store.chunk - 32;
    CHECK(read_base_range(store, store.binding, offset, out, base_verify_t::on, &state));
    CHECK(std::ranges::equal(out, std::span(data).subspan(offset, out.size())));
    CHECK(same_state(state, before));
    CHECK(store.reads.size() == 2);
    CHECK(store.reads[0].first == 0 && store.reads[0].second == store.chunk);
    CHECK(store.reads[1].first == store.chunk && store.reads[1].second == 47);
}

void
test_snapshot_cache()
{
    external_store_t    store;
    auto               &binding = store.binding;
    base_verify_state_t state;
    output_t            out;
    CHECK(read_base_range(store, binding, 0, out, base_verify_t::on, &state));
    CHECK(store.stats == 1 && store.reads.size() == 2);
    CHECK(same_state(state, {true, binding.key, binding.version, binding.size, *binding.sha256, &store}));
    CHECK(read_base_range(store, binding, 13, out, base_verify_t::on, &state));
    CHECK(store.stats == 2 && store.reads.size() == 3);
    CHECK(store.reads.back().first == 13 && store.reads.back().second == out.size());
    CHECK(std::ranges::equal(out, std::span(store.data).subspan(13, out.size())));
    store.data.pop_back();
    expect_error(store, binding, 0, base_verify_t::on, errc_t::short_object, state);
    CHECK(store.stats == 3 && store.reads.size() == 3);
}

void
test_pin_checks()
{
    external_store_t    store;
    base_verify_state_t state;
    output_t            out;
    CHECK(read_base_range(store, store.binding, 61, out, base_verify_t::on, &state));
    CHECK(state.digest_verified && store.reads.size() == 2);
    store.wrong_version = true;
    for (auto verify : {base_verify_t::on, base_verify_t::off})
        expect_error(store, store.binding, 61, verify, errc_t::corrupt, state);
    CHECK(store.stats == 3 && store.reads.size() == 2);
    store.wrong_version     = false;
    store.supports_versions = false;
    expect_error(store, store.binding, 61, base_verify_t::on, errc_t::unsupported, state);
    CHECK(store.reads.size() == 2);

    // The same key, version, size and expected digest in another store are not a cache hit.
    external_store_t other;
    other.data.back() ^= std::byte{1};
    expect_error(other, other.binding, 61, base_verify_t::on, errc_t::corrupt, state);
    CHECK(other.reads.size() == 2);
    other.binding.version.assign(1025, 'v');
    expect_error(other, other.binding, 61, base_verify_t::off, errc_t::invalid_argument, state);
    other.binding.version = "\xc0\xaf";
    expect_error(other, other.binding, 61, base_verify_t::off, errc_t::invalid_argument, state);
    CHECK(other.stats == 1);
}

void
test_snapshot_identity_change()
{
    for (bool change_key : {true, false}) {
        external_store_t    store;
        auto               &binding = store.binding;
        base_verify_state_t state;
        output_t            out;
        CHECK(read_base_range(store, binding, 0, out, base_verify_t::on, &state));
        CHECK(state.digest_verified && store.reads.size() == 2);
        const auto full_stream = store.reads;
        store.reads.clear();

        if (change_key)
            binding.key = "other";
        else
            binding.version = "v2";
        store.data.back() ^= std::byte{1}; // Outside the slice; keep the original digest.
        expect_error(store, binding, 0, base_verify_t::on, errc_t::corrupt, state);
        CHECK(store.reads == full_stream && !state.digest_verified);
    }
}

void
test_snapshot_mismatch()
{
    external_store_t    store;
    auto               &binding = store.binding;
    base_verify_state_t state{true, binding.key, binding.version, binding.size, *binding.sha256, &store};
    (*binding.sha256)[0] ^= 1;
    expect_error(store, binding, 0, base_verify_t::on, errc_t::corrupt, state);
    CHECK(!state.digest_verified && store.reads.size() == 2);
}

void
test_partial_failure(base_verify_t verify)
{
    external_store_t store;
    store.fail_read = verify == base_verify_t::on ? 2 : 1;
    base_verify_state_t state;
    expect_error(store, store.binding, 0, verify, errc_t::io_error, state);
    CHECK(store.reads.size() == store.fail_read && !state.digest_verified);
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        for (auto verify : {base_verify_t::off, base_verify_t::on}) {
            test_bounds(verify);
            test_partial_failure(verify);
        }
        test_local_verification();
        test_seeded_local_state();
        test_no_digest();
        test_range_only();
        test_single_stream();
        test_snapshot_cache();
        test_pin_checks();
        test_snapshot_identity_change();
        test_snapshot_mismatch();
        test_uncertain_ref_writes();
    });
}
