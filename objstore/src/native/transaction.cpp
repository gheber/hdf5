#include "native.hpp"
#include "../index_stats.hpp"

#ifdef OBJSTORE_WITH_S3
#include "objstore/s3_store.hpp"
#endif
#ifdef OBJSTORE_LIVE_S3_SLOTS
#include "s3_slot_store.hpp"
#endif

namespace {
using namespace objstore;

// Serialized by the caller. Never recycle a serial, including across H5close.
uint64_t last_serial;

template <size_t N>
void
save_id(char (&dest)[2 * N + 1], const std::array<uint8_t, N> &id) noexcept
{
    // Do not allocate after a conditional write.
    constexpr char hex[] = "0123456789abcdef";
    size_t         i     = 0;
    for (auto b : id) {
        dest[i++] = hex[b >> 4];
        dest[i++] = hex[b & 15];
    }
    dest[i] = '\0';
}

bool
pending(os_state_t state) noexcept
{
    return state == OS_READY || state == OS_ACTIVE || state == OS_CLOSED || state == OS_FAILED ||
           state == OS_ELIGIBLE;
}

bool
intent_matches(os_txn &t) noexcept
{
    unsigned intent = 0;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(&t, "H5Fget_intent");
    if (nt::take(nt::fault_t::intent, t.info.serial))
        return false;
#endif
    auto rc = H5Fget_intent(t.primary, &intent);
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    if (auto entry = event.entry())
        entry->flags = intent;
    event.finish(rc);
#endif
    return rc >= 0 && intent == t.flags();
}

// A second file id and a second reference to this id are different blockers.
enum class blockers_t { none, children, files, error };
blockers_t
blockers(const os_txn &t) noexcept
{
    int  refs  = H5Iget_ref(t.primary);
    auto files = H5Fget_obj_count(t.primary, H5F_OBJ_FILE);
    auto all   = H5Fget_obj_count(t.primary, H5F_OBJ_ALL);
    if (refs < 1 || files < 1 || all < files)
        return blockers_t::error;
    if (refs != 1 || files != 1)
        return blockers_t::files;
    return all == 1 ? blockers_t::none : blockers_t::children;
}

bool
check_retained_id(os_txn &t) noexcept
{
    auto valid         = H5Iis_valid(t.primary);
    t.validity_pending = valid < 0;
    if (!valid)
        t.primary = H5I_INVALID_HID;
    return !t.validity_pending;
}

herr_t
close_primary(os_txn &t) noexcept
{
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(&t, "H5Fclose");
#endif
    t.closing_primary = true;
    auto rc           = H5Fclose(t.primary);
    t.closing_primary = false;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    event.finish(rc);
#endif
    if (!t.first_close)
        t.first_close = rc;
    // On success even a validity probe risks looking at a recycled id.
    if (rc >= 0)
        t.primary = H5I_INVALID_HID;
    else
        check_retained_id(t);
    return rc;
}

// H5Fclose precedes publication. Report once, just before the session is destroyed.
void
report_index(const os_txn &t) noexcept
{
    if (!t.session || t.damaged || !t.session->index_stats())
        return;
    stats_line_t line;
    line.field("native_serial", t.info.serial);
    line.field("writer", t.mode == OS_UPDATE);
    line.field("published", t.info.state == OS_PUBLISHED);
    line.finish(*t.session);
}

os_result_t
discard(os_txn &t, os_state_t state) noexcept
{
    report_index(t);
    auto session = std::move(t.session);
    if (session && !t.damaged && session->state() == session_state_t::open) {
        try {
            if (!session->abort())
                return t.fail();
        }
        catch (...) {
            t.exception();
            return t.fail();
        }
    }
    t.info.state = state;
    return OS_OK;
}

os_result_t
gate(os_txn &t) noexcept
{
    if (t.info.veto || t.damaged || t.info.first_failure || t.attached())
        return t.fail(OS_REFUSED);
    if (t.mode == OS_FORK)
        return OS_OK;
    if (t.mode != OS_UPDATE || !t.detached_cleanly || !t.first_close || *t.first_close < 0)
        return t.fail(OS_REFUSED);
    t.sizes();
    if (t.info.eoa != t.info.eof) {
        t.diagnose("invalid_argument", "eoa_ne_eof");
        return t.fail(OS_REFUSED);
    }
    try {
        if (auto e = t.session->sticky_error()) {
            t.diagnose(to_string(e->code), to_string(e->reason));
            return t.fail(OS_REFUSED);
        }
    }
    catch (...) {
        t.exception();
        return t.fail();
    }
    return OS_OK;
}
} // namespace

os_result_t
os_store_open(const char *lineage, const char *external, os_store_t **out)
try {
    if (!out)
        return OS_INVALID;
    *out = nullptr;
    if (!lineage || !*lineage || !external || !*external)
        return OS_INVALID;
    auto backend = objstore::local_store_t::open({lineage, external, false});
    if (!backend)
        return backend.error().code == objstore::errc_t::invalid_argument ? OS_INVALID : OS_ERROR;
    auto store     = std::make_unique<os_store>();
    store->backend = std::move(*backend);
    *out           = store.release();
    return OS_OK;
}
catch (...) {
    return OS_ERROR;
}

os_result_t
os_store_open_s3(const os_s3_config_t *s3, const char *lineage, const char *external, os_store_t **out)
try {
    if (!out)
        return OS_INVALID;
    *out = nullptr;
    if (!s3 || !s3->bucket || !s3->region || (!lineage != !external) ||
        (lineage && (!*lineage || !*external)) || (s3->immutable_key_count && !s3->immutable_keys))
        return OS_INVALID;
    // Same limits as s3_store_t: nonempty bucket and region, and a port that fits in 16 bits.
    if (!*s3->bucket || !*s3->region || s3->loopback_port > 65535)
        return OS_INVALID;
#ifdef OBJSTORE_WITH_S3
    objstore::s3_store_config_t cfg;
    cfg.bucket        = s3->bucket;
    cfg.region        = s3->region;
    cfg.loopback_port = s3->loopback_port;
    if (s3->lineage_prefix)
        cfg.lineage_prefix = s3->lineage_prefix;
    if (s3->external_prefix)
        cfg.external_prefix = s3->external_prefix;
    for (size_t i = 0; i < s3->immutable_key_count; ++i) {
        if (!s3->immutable_keys[i])
            return OS_INVALID;
        cfg.immutable_external_keys.insert(s3->immutable_keys[i]);
    }
    auto remote = objstore::s3_store_t::open(cfg);
    if (!remote)
        return remote.error().code == objstore::errc_t::invalid_argument ? OS_INVALID : OS_ERROR;
    auto store       = std::make_unique<os_store>();
    store->read_only = true;
    if (!lineage)
        store->backend = std::move(*remote);
    else {
        // The local lineage must already hold the imported commit; never create it.
        auto local = objstore::local_store_t::open({lineage, external, false});
        if (!local)
            return local.error().code == objstore::errc_t::invalid_argument ? OS_INVALID : OS_ERROR;
        store->source  = std::move(*remote);
        store->local   = std::move(*local);
        store->backend = std::make_unique<objstore::routed_store_t>(*store->source, *store->local);
    }
    *out = store.release();
    return OS_OK;
#else
    return OS_REFUSED;
#endif
}
catch (...) {
    return OS_ERROR;
}

os_result_t
os_store_open_s3_slots(const os_s3_slot_config_t *s3, os_store_t **out)
try {
    if (!out)
        return OS_INVALID;
    *out = nullptr;
    if (!s3 || !s3->bucket || !*s3->bucket || !s3->region || !*s3->region || !s3->prefix || !*s3->prefix ||
        !s3->lineage_id || !*s3->lineage_id || !s3->journal_dir || !*s3->journal_dir || !s3->loopback_port ||
        s3->loopback_port > 65535 || !s3->max_requests || !s3->timeout_ms)
        return OS_INVALID;
#ifdef OBJSTORE_LIVE_S3_SLOTS
    const m7_s3::live_write_config_t run{
        s3->bucket,        s3->region,       s3->prefix,      true,
        s3->loopback_port, s3->max_requests, s3->max_retries, s3->timeout_ms};
    auto store     = std::make_unique<os_store>();
    store->backend = m7_s3::s3_slot_store_t::loopback(run, m7_s3::slot_access_t::attach, s3->lineage_id);
    if (!store->backend)
        return OS_REFUSED;
    auto rc = os_store_bind_journal(store.get(), s3->journal_dir, m7_s3::slot_namespace(run).c_str(),
                                    s3->lineage_id);
    if (rc != OS_OK)
        return rc;
    *out = store.release();
    return OS_OK;
#else
    return OS_REFUSED;
#endif
}
catch (...) {
    return OS_ERROR;
}

os_result_t
os_store_bind_journal(os_store_t *store, const char *directory, const char *store_namespace,
                      const char *lineage_id)
try {
    if (!store || !directory || !store_namespace || !lineage_id)
        return OS_INVALID;
    if (store->read_only)
        return OS_REFUSED;
    if (store->users || store->journal)
        return OS_BUSY;
    auto id = objstore::parse_hex32(lineage_id);
    if (!id)
        return OS_INVALID;
    auto journal = objstore::local_journal_t::open(directory, {store_namespace, *id});
    if (!journal)
        return journal.error().code == objstore::errc_t::invalid_argument ? OS_INVALID : OS_ERROR;
    store->journal = std::move(*journal);
    return OS_OK;
}
catch (...) {
    return OS_ERROR;
}

os_result_t
os_store_free(os_store_t **store)
{
    if (!store)
        return OS_INVALID;
    if (*store && (*store)->users)
        return OS_BUSY;
    delete *store;
    *store = nullptr;
    return OS_OK;
}

os_result_t
os_begin(os_store_t *store, int mode, const char *selector, const char *new_branch, const char *name,
         int verify, os_txn_t **out)
{
    return os_begin_with_map(store, mode, selector, new_branch, name, verify, OS_MAP_FIXED, out);
}

static os_result_t
begin_transaction(os_store_t *store, int mode, const char *selector, const char *new_branch, const char *name,
                  int verify, int policy, size_t max_pages, os_txn_t **out)
try {
    using namespace objstore;
    if (!out)
        return OS_INVALID;
    *out = nullptr;
    if (!store || !selector || (policy < OS_MAP_FIXED || policy > OS_MAP_SCOPED_ADAPTIVE) ||
        (verify != 0 && verify != 1) ||
        (mode != OS_COMMIT && mode != OS_BRANCH && mode != OS_UPDATE && mode != OS_FORK))
        return OS_INVALID;
    if (mode == OS_FORK ? (name || !new_branch || !validate_branch_name(new_branch))
                        : (new_branch || !name || !*name))
        return OS_INVALID;
    if (last_serial == UINT64_MAX || store->users == UINT64_MAX)
        return OS_ERROR;
    // A routed store has local refs, so refuse by kind and not by capability.
    if (store->read_only && mode != OS_COMMIT)
        return OS_REFUSED;
    auto caps = store->backend->capabilities();
    if ((mode == OS_UPDATE || mode == OS_FORK) &&
        (!store->journal || store->journal->fenced() || !caps.writable_refs || !caps.non_reusable_tokens))
        return OS_REFUSED;
    auto t   = std::make_unique<os_txn>();
    t->store = store;
    t->mode  = static_cast<os_mode_t>(mode);
    if (mode == OS_COMMIT || mode == OS_FORK) {
        auto id = parse_hex64(selector);
        if (!id)
            return OS_INVALID;
        t->pin = *id;
    }
    else if (!validate_branch_name(selector))
        return OS_INVALID;

    t->info.serial = ++last_serial;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    t->observer  = nt::observe_txn(*t);
    t->dichotomy = nt::trace().dichotomy;
#endif
    auto &backend = t->backend();
    if (mode == OS_FORK) {
        if (!read_commit(backend, selector))
            return OS_ERROR;
        t->branch = new_branch;
    }
    else {
        t->name = name;
        engine_config_t cfg;
        cfg.index_stats                   = index_stats_enabled();
        cfg.page_cache_max                = max_pages;
        constexpr map_policy_t policies[] = {map_policy_t::fixed, map_policy_t::hybrid, map_policy_t::scoped,
                                             map_policy_t::scoped_adaptive};
        cfg.map_policy                    = policies[policy];
        cfg.base_verify                   = verify ? base_verify_t::on : base_verify_t::off;
        auto opened                       = mode == OS_COMMIT ? session_t::open_commit(backend, t->pin, cfg)
                                            : mode == OS_BRANCH
                                                ? session_t::open_branch_read(backend, selector, cfg)
                                                : session_t::open_branch_write(backend, *store->journal, selector, cfg);
        if (!opened)
            return OS_ERROR;
        t->session = std::move(*opened);
        t->pin     = t->session->pinned_commit();
        t->sizes();
    }
    save_id(t->info.pin, t->pin);
    t->info.state = OS_READY;
    ++store->users;
    *out = t.release();
    return OS_OK;
}
catch (...) {
    return OS_ERROR;
}

os_result_t
os_begin_with_map(os_store_t *store, int mode, const char *selector, const char *new_branch, const char *name,
                  int verify, int policy, os_txn_t **out)
{
    return begin_transaction(store, mode, selector, new_branch, name, verify, policy, 0, out);
}

os_result_t
os_begin_read_cached(os_store_t *store, int mode, const char *selector, const char *name, int verify,
                     size_t max_pages, os_txn_t **out)
{
    if (mode != OS_COMMIT && mode != OS_BRANCH) {
        if (out)
            *out = nullptr;
        return OS_INVALID;
    }
    return begin_transaction(store, mode, selector, nullptr, name, verify, OS_MAP_FIXED, max_pages, out);
}

os_result_t
os_open(os_txn_t *t, hid_t fapl, hid_t *file)
{
    if (file)
        *file = H5I_INVALID_HID;
    if (!t || t->mode == OS_FORK || t->info.state != OS_READY)
        return OS_INVALID;
    t->info.state = OS_OPENING;
    if (!file || !native_fapl(fapl, t))
        return t->fail(OS_INVALID);
    if (!t->info.eof)
        return t->fail(OS_REFUSED);
    const char *name  = t->name.c_str();
    unsigned    flags = t->flags();
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(t, "H5Fopen");
    if (nt::take(nt::fault_t::wrong_name, t->info.serial))
        name = "other.h5";
    if (nt::take(nt::fault_t::wrong_mode, t->info.serial))
        flags ^= H5F_ACC_RDWR;
#endif
    t->armed   = true;
    t->primary = H5Fopen(name, flags, fapl);
    t->armed   = false;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    event.finish(t->primary < 0 ? -1 : 0);
#endif
    if (t->primary < 0 || t->info.attachments != 1 || t->info.veto || !intent_matches(*t))
        return t->fail();
    t->info.state = OS_ACTIVE;
    *file         = t->primary;
    return OS_OK;
}

os_result_t
os_close(os_txn_t *t)
{
    if (!t || t->info.state != OS_ACTIVE)
        return OS_INVALID;
    if (t->primary < 0 || t->info.attachments != 1)
        return t->fail();
    auto blocked = blockers(*t);
    if (blocked == blockers_t::error)
        return t->fail();
    if (blocked == blockers_t::files)
        return t->fail(OS_BUSY);
    if (blocked == blockers_t::children) {
        t->fail();
        close_primary(*t); // SEMI must refuse; this call can never qualify.
        return OS_BUSY;
    }
    if (!intent_matches(*t))
        return t->fail();
    t->info.state = OS_CLOSING;
    if (close_primary(*t) < 0 || !t->detached_cleanly || t->attached() || t->info.veto)
        return t->fail();
    t->info.state = OS_CLOSED;
    return OS_OK;
}

os_result_t
os_decide(os_txn_t *t, int app_ok)
{
    if (!t || !pending(t->info.state) || (app_ok != 0 && app_ok != 1))
        return OS_INVALID;
    if (!app_ok)
        return t->fail(OS_OK);
    if (!((t->mode == OS_FORK && t->info.state == OS_READY) ||
          (t->mode == OS_UPDATE && t->info.state == OS_CLOSED)))
        return OS_INVALID;
    auto rc = gate(*t);
    if (rc == OS_OK)
        t->info.state = OS_ELIGIBLE;
    return rc;
}

os_result_t
os_publish(os_txn_t *t)
{
    using namespace objstore;
    if (!t)
        return OS_INVALID;
    if (t->info.state == OS_UNRESOLVED)
        return OS_BUSY;
    if (t->info.state != OS_ELIGIBLE)
        return OS_REFUSED;
    auto rc = gate(*t);
    if (rc != OS_OK)
        return rc;
    t->info.state = OS_UNRESOLVED;
    try {
        auto r = t->mode == OS_FORK ? fork_branch(t->backend(), *t->store->journal, t->pin, t->branch)
                                    : t->session->publish();
        if (!is_all_zero(r.op))
            save_id(t->info.operation, r.op);
        if (r.commit_id != sha256_t{})
            save_id(t->info.attempted, r.commit_id);
        if (r.status != publish_status_t::published)
            t->diagnose(to_string(r.error.code), to_string(r.error.reason));
        switch (r.status) {
            case publish_status_t::published:
                t->info.state = OS_PUBLISHED;
                return OS_OK;
            case publish_status_t::lost:
                t->info.state = OS_DEFEATED;
                return OS_LOST;
            case publish_status_t::refused:
                return t->fail(OS_REFUSED);
            case publish_status_t::journal_uncertain:
                break;
            case publish_status_t::unknown:
                if (t->mode == OS_FORK) {
                    t->fork_op     = r.op;
                    t->fork_digest = r.intent_digest;
                }
                break;
        }
    }
    catch (...) {
        t->exception();
    }
    t->info.state = OS_UNRESOLVED;
    return OS_UNKNOWN;
}

namespace {
// The initial send also runs in OS_UNRESOLVED. Until it returns, neither the
// session nor the fork has a digest. Guard later journal and store callbacks.
struct recovery_guard_t {
    os_txn &txn;
    explicit recovery_guard_t(os_txn &t) : txn(t)
    {
        txn.recovering = true;
    }
    ~recovery_guard_t()
    {
        txn.recovering = false;
    }
};

os_result_t
recover(os_txn *t, std::optional<size_t> walk, os_recovery_t *out)
try {
    if (!out)
        return OS_INVALID;
    *out = {};
    if (!t || (walk && !*walk))
        return OS_INVALID;
    if (t->info.state != OS_UNRESOLVED)
        return OS_REFUSED;
    if (t->recovering || t->attached() || t->damaged)
        return OS_BUSY;
    recovery_guard_t  guard(*t);
    recovery_result_t proof;
    if (t->mode == OS_UPDATE && t->session) {
        auto result = walk ? t->session->reconcile(*walk) : t->session->retry_exact();
        if (!result)
            return OS_BUSY;
        proof = *result;
    }
    else if (t->mode == OS_FORK && t->fork_digest) {
        auto &journal = *t->store->journal;
        proof = walk ? reconcile(t->backend(), journal.binding(), journal, t->fork_op, *walk, *t->fork_digest)
                     : retry_exact(t->backend(), journal.binding(), journal, t->fork_op, *t->fork_digest);
    }
    else
        return OS_BUSY;

    *out = {OS_PROOF_UNKNOWN, proof.retryable, proof.backend_violation, proof.attempted};
    if (!proof.backend_violation && proof.outcome == recovery_outcome_t::ok) {
        out->outcome  = OS_PROOF_OK;
        t->info.state = OS_PUBLISHED;
        return OS_OK;
    }
    if (!proof.backend_violation && proof.outcome == recovery_outcome_t::lost) {
        out->outcome  = OS_PROOF_LOST;
        t->info.state = OS_DEFEATED;
        return OS_LOST;
    }
    return OS_UNKNOWN;
}
catch (...) {
    return OS_UNKNOWN;
}
} // namespace

os_result_t
os_reconcile(os_txn_t *t, uint64_t walk_limit, os_recovery_t *out)
{
    return recover(t, walk_limit > SIZE_MAX ? 0 : static_cast<size_t>(walk_limit), out);
}

os_result_t
os_retry_exact(os_txn_t *t, os_recovery_t *out)
{
    return recover(t, std::nullopt, out);
}

os_result_t
os_detach(os_txn_t *t)
try {
    if (!t)
        return OS_INVALID;
    if (t->recovering || t->attached() || t->info.borrows)
        return OS_BUSY;
    if (t->info.state != OS_UNRESOLVED)
        return OS_REFUSED;
    recovery_guard_t guard(*t);
    if (t->mode == OS_FORK) {
        if (!t->fork_digest || !t->store->journal->matches(t->fork_op, *t->fork_digest))
            return OS_BUSY;
    }
    else if (t->mode != OS_UPDATE || !t->session || !t->session->detach())
        return OS_BUSY;
    report_index(*t);
    t->session.reset();
    t->info.state = OS_DETACHED;
    return OS_OK;
}
catch (...) {
    return OS_BUSY;
}

os_result_t
os_release(os_txn_t *t)
{
    if (!t)
        return OS_INVALID;
    if (t->info.state == OS_RELEASED || t->info.state == OS_ABORTED)
        return OS_OK;
    if (t->info.state == OS_UNRESOLVED)
        return OS_BUSY;
    if (!pending(t->info.state))
        return OS_INVALID;
    t->fail();
    if (t->validity_pending && !check_retained_id(*t))
        return OS_ERROR;
    if (t->info.attachments) {
        if (t->primary < 0)
            return OS_BUSY;
        auto blocked = blockers(*t);
        if (blocked != blockers_t::none)
            return blocked == blockers_t::error ? OS_ERROR : OS_BUSY;
    }
    // Failed closing I/O can leave a valid id without a driver instance.
    // Do not issue object queries on that id.
    if (t->primary >= 0 && close_primary(*t) < 0)
        return OS_ERROR;
    return t->attached() ? OS_BUSY : discard(*t, OS_RELEASED);
}

os_result_t
os_abort(os_txn_t *t)
{
    if (!t)
        return OS_INVALID;
    if (t->info.state == OS_ABORTED)
        return OS_OK;
    if (t->info.state == OS_UNRESOLVED || t->attached())
        return OS_BUSY;
    if (!pending(t->info.state) && t->info.state != OS_RELEASED)
        return OS_INVALID;
    t->info.veto = 1;
    return discard(*t, OS_ABORTED);
}

os_result_t
os_info(const os_txn_t *t, os_info_t *out)
{
    if (!t || !out)
        return OS_INVALID;
    *out           = t->info;
    out->owns_file = t->primary >= 0;
    return OS_OK;
}

os_result_t
os_free(os_txn_t **handle)
{
    if (!handle)
        return OS_INVALID;
    auto t = *handle;
    if (!t)
        return OS_OK;
    if (t->attached() || t->info.borrows ||
        (t->info.state != OS_ABORTED && t->info.state != OS_PUBLISHED && t->info.state != OS_DEFEATED &&
         t->info.state != OS_DETACHED))
        return OS_BUSY;
    report_index(*t);
    --t->store->users;
    delete t;
    *handle = nullptr;
    return OS_OK;
}
