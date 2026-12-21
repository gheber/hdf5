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

// Live recovery. `installed` is the checksum that persist reported for this operation. The record is
// loaded once, must carry exactly that checksum, and that same load drives the recovery. A changed,
// missing or unreadable record gives `unknown` and never reaches the sender.
recovery_result_t reconcile(object_store_t &store, const journal_binding_t &binding,
                            const local_journal_t &journal, const id128_t &op, std::size_t walk_limit,
                            const sha256_t &installed) noexcept;
recovery_result_t retry_exact(object_store_t &store, const journal_binding_t &binding,
                              const local_journal_t &journal, const id128_t &op,
                              const sha256_t &installed) noexcept;

enum class cleanup_t { refused, failed, retired };

struct retirement_result_t {
    recovery_result_t proof;
    cleanup_t         cleanup = cleanup_t::refused;
};

// Serialize with all journal operations. Only a fresh terminal proof permits removal.
retirement_result_t retire(object_store_t &store, const journal_binding_t &binding, local_journal_t &journal,
                           id128_t op, std::size_t walk_limit) noexcept;

} // namespace objstore
