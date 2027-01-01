#pragma once

// Retained create-only S3 slot backend. The reservation, strong consistency, exclusive conditional
// creation and permanent retention of every slot are prerequisites, not measured properties.
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "objstore/object_store.hpp"
#include "objstore/publication_journal.hpp"
#include "objstore/s3_store.hpp"
#include "node_bundle.hpp"
#include "s3_transport.hpp"

namespace m7_s3 {

std::string slot_namespace(const live_write_config_t &run);

class s3_slot_store_t final : public objstore::object_store_t, public objstore::bundle_store_t {
  public:
    static std::unique_ptr<s3_slot_store_t> open(const live_write_config_t &run, bool bundle = false);
    static std::unique_ptr<s3_slot_store_t> loopback(const live_write_config_t &run, slot_access_t access,
                                                     const std::string &identity);

    bool accepts_recovery(const objstore::journal_binding_t &binding,
                          const objstore::journal_intent_t  &intent) override;

    objstore::store_capabilities_t capabilities() const noexcept override;
    bool                           concurrent_sibling_heads() const noexcept override;
    // The slot reader always verifies the checked total on a ranged GET.
    bool
    checks_pack_size_on_get() const noexcept override
    {
        return true;
    }
    bool
    allows_scoped_writer_gap() const noexcept override
    {
        return writer_;
    }
    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t k, std::string_view id, std::span<const std::byte> d) override;
    bool
    uses_bundle() const noexcept override
    {
        return bundle_;
    }
    bool
    bundle_readback() const noexcept override
    {
        return full_creation_readback();
    }
    bool                                        full_creation_readback() const noexcept override;
    objstore::result_t<objstore::object_meta_t> stat_immutable(objstore::immutable_kind_t k,
                                                               std::string_view           id) override;
    objstore::result_t<std::vector<std::byte>>  get_immutable(objstore::immutable_kind_t k,
                                                              std::string_view id, std::uint64_t max) override;
    objstore::result_t<void> get_immutable_range(objstore::immutable_kind_t k, std::string_view id,
                                                 std::uint64_t off, std::span<std::byte> out) override;
    objstore::result_t<void>
    get_checked_pack_range(std::string_view id, std::uint64_t checked_size, std::uint64_t off,
                           std::span<std::byte> out) override
    {
        return reader_->get_checked_pack_range(id, checked_size, off, out);
    }
    objstore::result_t<objstore::object_meta_t> stat_external(const objstore::external_ref_t &e) override;
    objstore::result_t<void> get_external_range(const objstore::external_ref_t &e, std::uint64_t off,
                                                std::span<std::byte> out) override;

    objstore::result_t<objstore::ref_object_t> get_ref(std::string_view branch) override;
    objstore::result_t<objstore::ref_object_t> get_ref_fast(std::string_view branch, std::uint64_t hint = 0);

    // Serialized fixture hook. Never turn a genuine error or a 412 into a simulated success.
    bool drop_next_ack = false;

    objstore::put_ref_result_t put_ref(std::string_view branch, std::span<const std::byte> body,
                                       const objstore::ref_condition_t &condition) override;

  private:
    static std::unique_ptr<s3_slot_store_t>
    make(const live_write_config_t &run, std::unique_ptr<transport_t> client, const std::string &identity);

    s3_slot_store_t(const live_write_config_t &run, std::unique_ptr<transport_t> client,
                    std::unique_ptr<objstore::s3_store_t> reader, const std::string &identity);

    static std::string directory(std::string_view branch);
    void               remember(const std::string &dir, std::uint64_t n);
    bool               missing(const response_t &r, std::string_view key) const;

    struct chain_t {
        objstore::ref_object_t head;
        std::uint64_t          last = 0, successor = 1;
    };
    objstore::result_t<chain_t> scan(const std::string &dir, const objstore::if_match_t *match = nullptr,
                                     const objstore::frozen_ref_request_t *request = nullptr);

    std::unique_ptr<transport_t>          client_;
    std::unique_ptr<objstore::s3_store_t> reader_;
    std::string                           namespace_, identity_, run_root_;
    bool                                  writer_;
    immutable_readback_t                  readback_;
    bool                                  sibling_heads_;
    bool                                  bundle_ = false;
    std::mutex                            mu_;
    std::map<std::string, std::uint64_t>  seen_;
};

} // namespace m7_s3
