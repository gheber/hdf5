#include <set>

#include "objstore/publication_recovery.hpp"

namespace objstore {
namespace {
using outcome = recovery_outcome_t;

recovery_result_t
observe(object_store_t &store, const journal_intent_t &intent, std::size_t limit)
{
    const auto &request = intent.request;
    const auto &prior   = request.prior();
    auto        current = read_ref(store, request.branch());
    if (!current)
        return {.retryable = !prior && current.error().code == errc_t::not_found};
    const auto &head = current->head;
    if (!prior)
        return {head.incarnation == request.head().incarnation ? outcome::ok : outcome::lost};

    const bool same_token = current->version_token == prior->version_token;
    if (head.incarnation != prior->head.incarnation || same_token != (head == prior->head))
        return {.backend_violation = true};
    if (same_token)
        return {.retryable = true};
    if (head.generation == prior->head.generation || head.tip_commit_id == prior->head.tip_commit_id)
        return {.backend_violation = true};

    std::set<sha256_t> seen;
    auto               tip = head.tip_commit_id;
    for (std::size_t depth = 0; depth < limit; ++depth) {
        if (!seen.insert(tip).second)
            return {};
        auto commit = read_commit(store, format_hex64(tip));
        if (!commit)
            return {};
        if (commit->op_id == intent.op && commit->branch == request.branch())
            return tip == request.head().tip_commit_id ? recovery_result_t{outcome::ok}
                                                       : recovery_result_t{.backend_violation = true};
        if (tip == prior->head.tip_commit_id)
            return {outcome::lost};
        if (!commit->parent_id)
            return {};
        tip = *commit->parent_id;
    }
    return {};
}

bool
valid_target(object_store_t &store, const journal_intent_t &intent)
{
    const auto &request = intent.request;
    auto        target  = read_commit(store, format_hex64(request.head().tip_commit_id));
    if (!target)
        return false;
    // A fork names an existing commit with its own branch and operation.
    if (intent.kind == publication_kind_t::fork)
        return target->op_id != intent.op;
    if (target->op_id != intent.op || target->branch != request.branch())
        return false;
    if (intent.kind == publication_kind_t::genesis)
        return !target->parent_id;
    return target->parent_id == request.prior()->head.tip_commit_id;
}

result_t<journal_intent_t>
load_intent(const local_journal_t &journal, const id128_t &op, const sha256_t *installed)
{
    return installed ? journal.load(op, *installed) : journal.load(op);
}

recovery_result_t
reconcile_impl(object_store_t &store, const journal_binding_t &binding, const local_journal_t &journal,
               const id128_t &op, std::size_t walk_limit, const sha256_t *installed) noexcept
{
    try {
        if (binding != journal.binding())
            return {};
        auto intent = load_intent(journal, op, installed);
        if (!intent || !store.capabilities().non_reusable_tokens || !store.accepts_recovery(binding, *intent) ||
            !valid_target(store, *intent))
            return {};
        auto result = observe(store, *intent, walk_limit);
        result.retryable &= store.capabilities().writable_refs;
        return result;
    }
    catch (...) {
        return {};
    }
}
} // namespace

recovery_result_t
reconcile(object_store_t &store, const journal_binding_t &binding, const local_journal_t &journal,
          const id128_t &op, std::size_t walk_limit) noexcept
{
    return reconcile_impl(store, binding, journal, op, walk_limit, nullptr);
}

recovery_result_t
reconcile(object_store_t &store, const journal_binding_t &binding, const local_journal_t &journal,
          const id128_t &op, std::size_t walk_limit, const sha256_t &installed) noexcept
{
    return reconcile_impl(store, binding, journal, op, walk_limit, &installed);
}

retirement_result_t
retire(object_store_t &store, const journal_binding_t &binding, local_journal_t &journal, id128_t op,
       std::size_t walk_limit) noexcept
{
    const auto proof = reconcile(store, binding, journal, op, walk_limit);
    if (proof.outcome != outcome::ok && proof.outcome != outcome::lost)
        return {proof};
    try {
        if (journal.remove_resolved(op))
            return {proof, cleanup_t::retired};
    }
    catch (...) {
        // Failure to construct the local filename cannot change the proof.
    }
    return {proof, cleanup_t::failed};
}

namespace {
recovery_result_t
retry_impl(object_store_t &store, const journal_binding_t &binding, const local_journal_t &journal,
           const id128_t &op, const sha256_t *installed) noexcept
{
    recovery_result_t result;
    try {
        const auto caps = store.capabilities();
        if (binding != journal.binding() || !caps.writable_refs || !caps.non_reusable_tokens)
            return {};
        auto intent = load_intent(journal, op, installed);
        if (!intent || !store.accepts_recovery(binding, *intent))
            return {};
        // A changed token already precludes retry. Leave ancestry proofs to reconcile.
        auto observation = observe(store, *intent, 0);
        if (!observation.retryable)
            return {.backend_violation = observation.backend_violation};
        if (!valid_target(store, *intent))
            return {};
        result.attempted = true;
        auto reply       = submit_ref(store, intent->request);
        if (reply.outcome == cas_outcome_t::ok && reply.err == errc_t::ok) {
            const auto &prior = intent->request.prior();
            if (reply.version_token.empty() || (prior && reply.version_token == prior->version_token))
                result.backend_violation = true;
            else
                result.outcome = outcome::ok;
        }
    }
    catch (...) {
        // Even a thrown send or a retry 412 can hide a successful original.
    }
    return result;
}
} // namespace

recovery_result_t
retry_exact(object_store_t &store, const journal_binding_t &binding, const local_journal_t &journal,
            const id128_t &op) noexcept
{
    return retry_impl(store, binding, journal, op, nullptr);
}

recovery_result_t
retry_exact(object_store_t &store, const journal_binding_t &binding, const local_journal_t &journal,
            const id128_t &op, const sha256_t &installed) noexcept
{
    return retry_impl(store, binding, journal, op, &installed);
}
} // namespace objstore
