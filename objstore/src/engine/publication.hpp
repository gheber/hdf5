#pragma once

#include "objstore/engine.hpp"
#include "objstore/publication_journal.hpp"

namespace objstore {

struct node_bundle_t;

// Only these write-and-stage operations can use the store's immediate readback. Their inputs
// are the intended objects, never receipts from an earlier upload or another store.
class staged_writer_t {
  public:
    static eresult_t<sha256_t> pack(object_store_t &store, staged_ledger_t &ledger, std::uint8_t log2,
                                    std::span<const std::byte>          payload,
                                    std::shared_ptr<const leaf_pack_t> &metadata, bool scoped = false);
    static eresult_t<sha256_t> dense_root(object_store_t &store, staged_ledger_t &ledger,
                                           std::vector<std::byte> bytes, index_stats_t *stats);
    static eresult_t<sha256_t> scoped_leaf(object_store_t &store, staged_ledger_t &ledger,
                                            const scoped_leaf_t &leaf, index_stats_t *stats);
    static eresult_t<sha256_t> node(object_store_t &store, staged_ledger_t *ledger, const node_t &node,
                                    std::optional<write_object_result_t> *pending_sibling,
                                    index_stats_t                        *stats);
    static eresult_t<sha256_t> bundle(object_store_t &store, staged_ledger_t &ledger,
                                      const node_bundle_t &bundle, index_stats_t *stats);
    static eresult_t<sha256_t> commit(object_store_t &store, staged_ledger_t &ledger, const commit_t &value);

    static engine_error_t
    upload_error(error_t error)
    {
        const auto reason = error.code == errc_t::conflict ? reason_t::conflict : reason_t::upload_failed;
        return {error.code, reason, std::move(error.message)};
    }

  private:
    static eresult_t<sha256_t>
    finish(object_store_t &store, staged_ledger_t *ledger, immutable_kind_t kind,
           result_t<write_object_result_t> written)
    {
        if (!written) {
            if (ledger)
                ledger->veto(written.error());
            return std::unexpected(upload_error(std::move(written.error())));
        }
        if (ledger) {
            auto recorded =
                ledger->verify(store, kind, written->id, written->encoded_size, &written->receipt, true);
            if (!recorded)
                return std::unexpected(upload_error(std::move(recorded.error())));
        }
        return written->id;
    }
};

struct prepared_publication_t {
    id128_t              op;
    publication_kind_t   kind;
    frozen_ref_request_t request;
    staged_ledger_t      ledger;
};

} // namespace objstore
