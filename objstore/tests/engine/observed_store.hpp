#pragma once

#include "objstore/object_store.hpp"

namespace objstore_test {

// Observe the actual store calls, including losing CAS attempts that leave no trace on disk.
class observed_store_t : public objstore::object_store_t {
  public:
    explicit observed_store_t(object_store_t &store) : store_(store)
    {
    }

    unsigned                  packs = 0, nodes = 0, commits = 0, refs = 0;
    objstore::ref_condition_t last_condition;

    objstore::store_capabilities_t
    capabilities() const noexcept override
    {
        return store_.capabilities();
    }

    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t kind, std::string_view id,
                  std::span<const std::byte> data) override
    {
        switch (kind) {
            case objstore::immutable_kind_t::pack:
                ++packs;
                break;
            case objstore::immutable_kind_t::node:
                ++nodes;
                break;
            case objstore::immutable_kind_t::commit:
                ++commits;
                break;
        }
        return store_.put_immutable(kind, id, data);
    }

    objstore::put_ref_result_t
    put_ref(std::string_view name, std::span<const std::byte> body,
            const objstore::ref_condition_t &cond) override
    {
        ++refs;
        last_condition = cond;
        return store_.put_ref(name, body, cond);
    }

    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view name) override
    {
        return store_.get_ref(name);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t kind, std::string_view id) override
    {
        return store_.stat_immutable(kind, id);
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        return store_.get_immutable(kind, id, limit);
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        return store_.get_immutable_range(kind, id, offset, out);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &ext) override
    {
        return store_.stat_external(ext);
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &ext, std::uint64_t offset,
                       std::span<std::byte> out) override
    {
        return store_.get_external_range(ext, offset, out);
    }

  private:
    object_store_t &store_;
};

} // namespace objstore_test
