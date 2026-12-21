#pragma once

#include "objstore/engine.hpp"
#include "objstore/publication_journal.hpp"

namespace objstore {

// M1 computes the digest and length from the same encoded bytes sent to the store.
// A failed put has no receipt, but must still poison the publication ledger.
inline eresult_t<sha256_t>
stage_upload(object_store_t &store, staged_ledger_t *ledger, immutable_kind_t kind,
             result_t<write_object_result_t> written)
{
    if (written && ledger) {
        auto recorded = ledger->record(store, kind, written->id, written->encoded_size, written->receipt);
        if (!recorded)
            written = std::unexpected(std::move(recorded.error()));
    }
    else if (!written && ledger)
        ledger->veto(written.error());
    if (written)
        return written->id;
    auto      &error  = written.error();
    const auto reason = error.code == errc_t::conflict ? reason_t::conflict : reason_t::upload_failed;
    return std::unexpected(engine_error_t{error.code, reason, std::move(error.message)});
}

struct prepared_publication_t {
    id128_t              op;
    publication_kind_t   kind;
    frozen_ref_request_t request;
    staged_ledger_t      ledger;
};

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
struct publication_observer_t {
    virtual ~publication_observer_t()                                = default;
    virtual void prepared(const prepared_publication_t &publication) = 0;
};
#endif

} // namespace objstore
