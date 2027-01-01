#pragma once

#include <memory>
#include <optional>
#include <set>
#include <string>

#include "objstore/object_store.hpp"

namespace m7_s3 {
class s3_slot_store_t;
class transport_t;
} // namespace m7_s3

namespace objstore {

struct s3_store_config_t {
    std::string           bucket;
    std::string           region;
    std::string           lineage_prefix  = "lineage"; // Retained immutable packs, nodes and commits.
    std::string           external_prefix = "external";
    std::set<std::string> immutable_external_keys; // Relative keys allowed without a version ID.
    unsigned              loopback_port = 0; // Nonzero selects anonymous HTTP on 127.0.0.1 for fixtures.
    // Validate pack sizes on GET for short prefetch and page misses with decoded headers.
    // Direct readers also fetch bounded commits and nodes without a preliminary HEAD.
    bool check_pack_size_on_get = false;
    // HTTP connections the transport may lease at once (1..256). Concurrent readers need one each.
    unsigned max_connections = 4;
    // Explicit, trusted HTTPS read origin only. An empty value is not an AWS default.
    std::optional<std::string> endpoint = std::nullopt;
};

class s3_store_t final : public object_store_t {
  public:
    static result_t<std::unique_ptr<s3_store_t>> open(const s3_store_config_t &cfg);
    ~s3_store_t() override;

    store_capabilities_t capabilities() const noexcept override;
    bool                 allows_parallel_pack_reads() const noexcept;
    bool                 checks_pack_size_on_get() const noexcept override;

    result_t<put_receipt_t>          put_immutable(immutable_kind_t kind, std::string_view id,
                                                   std::span<const std::byte> data) override;
    result_t<object_meta_t>          stat_immutable(immutable_kind_t kind, std::string_view id) override;
    result_t<std::vector<std::byte>> get_immutable(immutable_kind_t kind, std::string_view id,
                                                   std::uint64_t max_size) override;
    result_t<void> get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                                       std::span<std::byte> out) override;
    result_t<void> get_checked_pack_range(std::string_view id, std::uint64_t checked_size,
                                          std::uint64_t offset, std::span<std::byte> out) override;

    // Return the reported total for a prefix GET. Caller must compare it to decoded geometry.
    result_t<std::uint64_t> get_pack_prefix(std::string_view id, std::span<std::byte> out);

    result_t<object_meta_t> stat_external(const external_ref_t &ext) override;
    result_t<void>          get_external_range(const external_ref_t &ext, std::uint64_t offset,
                                               std::span<std::byte> out) override;

    result_t<ref_object_t> get_ref(std::string_view branch) override;
    put_ref_result_t       put_ref(std::string_view branch, std::span<const std::byte> body,
                                   const ref_condition_t &cond) override;

  private:
    friend class m7_s3::s3_slot_store_t;
    static result_t<std::unique_ptr<s3_store_t>> open_impl(const s3_store_config_t &cfg,
                                                           m7_s3::transport_t      *slot_client);
    struct impl_t;
    explicit s3_store_t(std::unique_ptr<impl_t> impl) noexcept;
    std::unique_ptr<impl_t> impl_;
};

} // namespace objstore
