#pragma once

#include "objstore/publication_journal.hpp"

namespace objstore {

enum class recovery_outcome_t { unknown, ok, lost };

struct recovery_result_t {
    recovery_outcome_t outcome           = recovery_outcome_t::unknown;
    bool               retryable         = false; // Observation only; never authorizes a later send.
    bool               backend_violation = false;
    bool               attempted         = false; // Entered the sender, even if delivery is uncertain.
};

// Supply the store's independently configured namespace and lineage. Serialize
// both operations under the journal owner. Neither removes an intent.
recovery_result_t reconcile(object_store_t &store, const journal_binding_t &binding,
                            const local_journal_t &journal, const id128_t &op,
                            std::size_t walk_limit) noexcept;
// Calling this function authorizes at most one submission, after fresh checks.
recovery_result_t retry_exact(object_store_t &store, const journal_binding_t &binding,
                              const local_journal_t &journal, const id128_t &op) noexcept;

} // namespace objstore
