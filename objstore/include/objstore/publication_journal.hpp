#pragma once

#include <filesystem>
#include <map>
#include <memory>

#include "objstore/store_io.hpp"

namespace objstore {

struct journal_binding_t {
    std::string store_namespace; // Caller-stable identifier, not an endpoint credential.
    id128_t     lineage;
    bool        operator==(const journal_binding_t &) const = default;
};

enum class publication_kind_t : std::uint8_t { genesis = 1, fork = 2, advance = 3 };

struct staged_object_t {
    immutable_kind_t kind;
    sha256_t         id;
    std::uint64_t    size;
    std::string      version;
    bool             operator==(const staged_object_t &) const = default;
};

// One ledger per preparation, externally serialized. Failure is sticky. Record all
// staged puts, including reuses; veto a failed put for which no receipt was returned.
class staged_ledger_t {
  public:
    result_t<void> record(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                          std::uint64_t intended_size, const put_receipt_t &receipt);
    // A path-copy hit has no PUT receipt. Verify the bytes between exact metadata reads.
    result_t<void> record_reuse(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                                std::uint64_t intended_size);
    // Two freshly written nodes, recorded in this order with the same checks as two record calls.
    // Only the two initial stat_immutable calls may overlap, and only when the store opts in
    // (which already accounts for any bound HTTP sink). Everything after them is serial, in order:
    // the first is fully verified and recorded before the second is judged; a failure vetoes.
    result_t<void> record_sibling_pair(object_store_t &store, const write_object_result_t &first,
                                       const write_object_result_t &second);
    void           veto(error_t error);

  private:
    friend class local_journal_t;
    friend class staged_writer_t;
    result_t<void> verify(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                          std::uint64_t intended_size, const put_receipt_t *receipt, bool immediate = false);
    // Pure with respect to the ledger and the store's state: no veto, no insertion, no cache.
    // `stat`, when given, is the already returned first stat_immutable result for this object.
    result_t<staged_object_t> validate(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                                       std::uint64_t intended_size, const put_receipt_t *receipt,
                                       result_t<object_meta_t> *stat = nullptr, bool immediate = false) const;
    result_t<void>            admit(const staged_object_t &object) const;
    result_t<void>            accept(staged_object_t object);
    std::map<std::pair<immutable_kind_t, sha256_t>, staged_object_t> objects_;
    std::optional<error_t>                                           error_;
};

struct journal_intent_t {
    id128_t                      op;
    publication_kind_t           kind;
    frozen_ref_request_t         request; // H1 also names the pending commit.
    std::vector<staged_object_t> staged;
};

struct journal_issue_t {
    std::string name; // Empty for a directory-wide error.
    error_t     error;
};

struct journal_scan_t {
    std::vector<journal_intent_t> intents;
    std::vector<journal_issue_t>  issues;
    bool
    complete() const noexcept
    {
        return issues.empty();
    }
};

struct retirement_result_t;

// Caller supplies a pre-existing durable private directory on a local filesystem.
// The directory inode is locked for this object's lifetime. Do not move, replace
// or edit the directory while owned. Serialize calls; do not inherit ownership across fork.
class local_journal_t {
  public:
    static result_t<std::unique_ptr<local_journal_t>> open(const std::filesystem::path &directory,
                                                           journal_binding_t            binding);
    ~local_journal_t();
    local_journal_t(const local_journal_t &)            = delete;
    local_journal_t &operator=(const local_journal_t &) = delete;

    // Success requires sync of both file and directory. An uncertain error fences
    // this owner; destructive cleanup is not safe. No calls to an object store.
    result_t<void> persist(const id128_t &op, publication_kind_t kind, const frozen_ref_request_t &request,
                           const staged_ledger_t &ledger, sha256_t *digest = nullptr);
    // Discovery only: preserve invalid records and report an incomplete inventory.
    journal_scan_t scan() const;

    const journal_binding_t &
    binding() const noexcept
    {
        return binding_;
    }
    // True once a directory update was uncertain. Every later call refuses; reopen and scan.
    bool
    fenced() const noexcept
    {
        return uncertain_;
    }
    // Fresh read of one final record. Validates it exactly as scan does, then syncs the file and
    // the directory so that a replay never rests on a record that is only visible, not durable.
    // A fenced owner refuses. Absence is not_found. Never sends.
    result_t<journal_intent_t> load(const id128_t &op) const;
    // The same fresh, synced read, which also requires the whole encoding to carry the checksum that
    // persist reported. The caller uses the returned intent itself; it never reloads after a check.
    result_t<journal_intent_t> load(const id128_t &op, const sha256_t &installed) const;
    // Compare a fresh, durable record with the complete encoding installed by persist.
    bool matches(const id128_t &op, const sha256_t &digest) const noexcept;

  private:
    friend retirement_result_t retire(object_store_t &, const journal_binding_t &, local_journal_t &, id128_t,
                                      std::size_t) noexcept;
    bool                       remove_resolved(const id128_t &op);
    explicit local_journal_t(journal_binding_t binding);
    journal_binding_t binding_;
    int               fd_        = -1;
    bool              uncertain_ = false;
};

} // namespace objstore
