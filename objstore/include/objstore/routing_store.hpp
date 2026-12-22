#pragma once

#include "objstore/object_store.hpp"

namespace objstore {

// Splits one logical store into a read-only external source and a local destination.
// External keys (stat_external, get_external_range) go only to `source`; lineage objects
// and refs go only to `destination`. The source is never asked to write, to read lineage
// objects or refs, and there is no fallback between the two. Borrows both stores, which
// must outlive this adapter. The wire format and object_store_t are unchanged.
class routed_store_t final : public object_store_t {
  public:
    routed_store_t(object_store_t &source, object_store_t &destination) noexcept
        : source_(source), destination_(destination)
    {
    }

    store_capabilities_t
    capabilities() const noexcept override
    {
        auto caps                       = destination_.capabilities();
        caps.supports_external_versions = source_.capabilities().supports_external_versions;
        return caps;
    }

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> data) override
    {
        return destination_.put_immutable(kind, id, data);
    }
    result_t<object_meta_t>
    stat_immutable(immutable_kind_t kind, std::string_view id) override
    {
        return destination_.stat_immutable(kind, id);
    }
    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t max_size) override
    {
        return destination_.get_immutable(kind, id, max_size);
    }
    result_t<void>
    get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        return destination_.get_immutable_range(kind, id, offset, out);
    }

    result_t<object_meta_t>
    stat_external(const external_ref_t &ext) override
    {
        return source_.stat_external(ext);
    }
    result_t<void>
    get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out) override
    {
        return source_.get_external_range(ext, offset, out);
    }

    result_t<ref_object_t>
    get_ref(std::string_view branch) override
    {
        return destination_.get_ref(branch);
    }
    put_ref_result_t
    put_ref(std::string_view branch, std::span<const std::byte> body, const ref_condition_t &cond) override
    {
        return destination_.put_ref(branch, body, cond);
    }

  private:
    object_store_t &source_;
    object_store_t &destination_;
};

} // namespace objstore
