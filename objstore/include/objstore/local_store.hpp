#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/object_store.hpp"

namespace objstore {

struct local_store_config_t {
    std::filesystem::path lineage_root;             // Required lineage directory.
    std::filesystem::path external_root;            // Required disjoint root for external keys.
    bool                  create_if_missing = true; // Create the lineage layout if absent.
};

// Single-process POSIX backend. Do not use an instance across fork(), in either
// process. Each process must open its own instance after fork() or exec().
class local_store_t final : public object_store_t {
  public:
    static result_t<std::unique_ptr<local_store_t>> open(const local_store_config_t &cfg);

    // Pinned commits only: no lock, publication metadata, fsync, or external root.
    static result_t<std::unique_ptr<local_store_t>> open_immutable_reader(const std::filesystem::path &root);

    ~local_store_t() override;

    local_store_t(const local_store_t &)            = delete;
    local_store_t &operator=(const local_store_t &) = delete;

    store_capabilities_t capabilities() const noexcept override;

    result_t<put_receipt_t>          put_immutable(immutable_kind_t kind, std::string_view id,
                                                   std::span<const std::byte> data) override;
    result_t<object_meta_t>          stat_immutable(immutable_kind_t kind, std::string_view id) override;
    result_t<std::vector<std::byte>> get_immutable(immutable_kind_t kind, std::string_view id,
                                                   std::uint64_t max_size) override;
    result_t<void> get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                                       std::span<std::byte> out) override;

    result_t<object_meta_t> stat_external(const external_ref_t &ext) override;
    result_t<void>          get_external_range(const external_ref_t &ext, std::uint64_t offset,
                                               std::span<std::byte> out) override;

    result_t<ref_object_t> get_ref(std::string_view branch) override;
    put_ref_result_t       put_ref(std::string_view branch, std::span<const std::byte> body,
                                   const ref_condition_t &cond) override;

  private:
    struct impl_t;
    explicit local_store_t(std::unique_ptr<impl_t> impl) noexcept;
    std::unique_ptr<impl_t> impl_;
};

} // namespace objstore
