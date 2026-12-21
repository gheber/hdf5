#pragma once

#include <string>
#include <vector>

#include "observed_store.hpp"

namespace objstore_test {

// Record read traffic, encoded pack lengths and the actual conditional request body.
struct counted_store_t : observed_store_t {
    using observed_store_t::observed_store_t;
    unsigned reads = 0, ref_reads = 0, external_reads = 0, pack_stats = 0;
    struct range_t {
        objstore::external_ref_t source;
        std::uint64_t            offset;
        std::size_t              length;
    };
    struct put_t {
        objstore::immutable_kind_t kind;
        std::string                id;
    };
    std::vector<range_t>     ranges;
    std::vector<put_t>       puts;
    std::vector<std::size_t> pack_sizes;
    std::vector<std::byte>   last_body;

    unsigned
    writes() const
    {
        return packs + nodes + commits + refs;
    }

    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t kind, std::string_view id,
                  std::span<const std::byte> data) override
    {
        puts.push_back({kind, std::string(id)});
        if (kind == objstore::immutable_kind_t::pack)
            pack_sizes.push_back(data.size());
        return observed_store_t::put_immutable(kind, id, data);
    }

    objstore::put_ref_result_t
    put_ref(std::string_view name, std::span<const std::byte> body,
            const objstore::ref_condition_t &cond) override
    {
        last_body.assign(body.begin(), body.end());
        return observed_store_t::put_ref(name, body, cond);
    }

    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view name) override
    {
        ++reads;
        ++ref_reads;
        return observed_store_t::get_ref(name);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t kind, std::string_view id) override
    {
        ++reads;
        if (kind == objstore::immutable_kind_t::pack)
            ++pack_stats;
        return observed_store_t::stat_immutable(kind, id);
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        ++reads;
        return observed_store_t::get_immutable(kind, id, limit);
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        ++reads;
        return observed_store_t::get_immutable_range(kind, id, offset, out);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &ext) override
    {
        ++reads;
        ++external_reads;
        return observed_store_t::stat_external(ext);
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &ext, std::uint64_t offset,
                       std::span<std::byte> out) override
    {
        ++reads;
        ++external_reads;
        ranges.push_back({ext, offset, out.size()});
        return observed_store_t::get_external_range(ext, offset, out);
    }
};

} // namespace objstore_test
