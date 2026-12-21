#pragma once

// Test-only advance oracle for checkpoint 1. No trace access, journal or replay.
#include <set>
#include <string>

#include "objstore/format.hpp"
#include "objstore/object_store.hpp"
#include "objstore/store_io.hpp"

namespace objstore_test::oracle {

// Forwards reads. Every write is refused and counted, so a test can show recovery wrote nothing.
class read_only_view_t final : public objstore::object_store_t {
  public:
    explicit read_only_view_t(objstore::object_store_t &inner) : inner_(inner)
    {
    }
    unsigned writes = 0, ref_reads = 0, commit_reads = 0;

    objstore::store_capabilities_t
    capabilities() const noexcept override
    {
        return inner_.capabilities();
    }
    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t, std::string_view, std::span<const std::byte>) override
    {
        ++writes;
        return std::unexpected(objstore::error_t{objstore::errc_t::unsupported, "read-only view"});
    }
    objstore::put_ref_result_t
    put_ref(std::string_view, std::span<const std::byte>, const objstore::ref_condition_t &) override
    {
        ++writes;
        return {objstore::cas_outcome_t::failed_pre_cas, objstore::errc_t::unsupported, {}, "read-only view"};
    }
    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view branch) override
    {
        ++ref_reads;
        return inner_.get_ref(branch);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t kind, std::string_view id) override
    {
        return inner_.stat_immutable(kind, id);
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        if (kind == objstore::immutable_kind_t::commit)
            ++commit_reads;
        return inner_.get_immutable(kind, id, limit);
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        return inner_.get_immutable_range(kind, id, offset, out);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &ext) override
    {
        return inner_.stat_external(ext);
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &ext, std::uint64_t offset,
                       std::span<std::byte> out) override
    {
        return inner_.get_external_range(ext, offset, out);
    }

  private:
    objstore::object_store_t &inner_;
};

enum class verdict_t { ok, lost, unknown };

struct frozen_t {
    std::string            branch;
    objstore::id128_t      op = {};
    objstore::loaded_ref_t prior;
};

inline verdict_t
decide(read_only_view_t &store, const frozen_t &f, unsigned walk_limit)
{
    using namespace objstore;
    auto current = read_ref(store, f.branch);
    if (!current || current->version_token.empty() || current->version_token == f.prior.version_token ||
        current->head.incarnation != f.prior.head.incarnation || current->head == f.prior.head)
        return verdict_t::unknown;

    std::set<std::string> seen;
    sha256_t              tip = current->head.tip_commit_id;
    for (unsigned depth = 0; depth < walk_limit; ++depth) {
        const auto hex = format_hex64(tip);
        if (!seen.insert(hex).second)
            return verdict_t::unknown;
        auto commit = read_commit(store, hex);
        if (!commit)
            return verdict_t::unknown;
        if (commit->op_id == f.op && commit->branch == f.branch)
            return verdict_t::ok;
        if (tip == f.prior.head.tip_commit_id)
            return verdict_t::lost;
        if (!commit->parent_id)
            return verdict_t::unknown;
        tip = *commit->parent_id;
    }
    return verdict_t::unknown;
}

} // namespace objstore_test::oracle
