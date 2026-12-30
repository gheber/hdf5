#pragma once

#include <map>

#include "objstore/store_io.hpp"

namespace objstore {

// Private objperf format. One physical node, never separately addressable children.
inline constexpr std::size_t k_bundle_leaves = 8;
struct bundled_leaf_t {
    node_t                 node;
    std::vector<std::byte> wire;
};
struct node_bundle_t {
    std::map<unsigned, bundled_leaf_t> leaves; // Keyed by root slot, in wire order.
    std::size_t                        encoded_size = 0;
};

// Private capability, forwarded by the native transaction observer. No public store ABI change.
struct bundle_store_t {
    virtual ~bundle_store_t()                 = default;
    virtual bool uses_bundle() const noexcept = 0;
    // Physical verification, independent of permission to skip a ledger stat.
    virtual bool bundle_readback() const noexcept = 0;
};

inline bool
uses_node_bundle(const object_store_t &store) noexcept
{
    const auto *provider = dynamic_cast<const bundle_store_t *>(&store);
    return provider && provider->uses_bundle();
}

result_t<std::vector<std::byte>> encode_bundle(const node_bundle_t &bundle);
result_t<node_bundle_t>          decode_bundle(std::span<const std::byte> bytes);
result_t<node_bundle_t>          read_bundle(object_store_t &store, const sha256_t &id);
result_t<write_object_result_t>  write_bundle(object_store_t &store, const node_bundle_t &bundle);

} // namespace objstore
