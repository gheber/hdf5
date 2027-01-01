#include <unistd.h>
#include "native.hpp"
#include "../engine/stage_observer.hpp"
#include "../store/node_bundle.hpp"

namespace objstore::native_test {
#if defined(OBJSTORE_ENABLE_TEST_HOOKS) && defined(OBJSTORE_WITH_S3)
m7_s3::http_sink_t
set_s3_http_sink(m7_s3::http_sink_t sink) noexcept
{
    return m7_s3::set_http_sink(sink);
}
#endif

trace_t &
trace() noexcept
{
    static trace_t state;
    return state;
}

bool
take(fault_t fault, uint64_t serial) noexcept
{
    auto &s = trace();
    if (s.fault != fault || (s.target && s.target != serial))
        return false;
    s.fault = fault_t::none;
    return true;
}

namespace {
template <class F>
void
record(F fn) noexcept
{
    if (!trace().enabled)
        return;
    try {
        fn();
    }
    catch (...) {
        trace().lost = true;
    }
}

void
stamp(stamp_t &s, const char *op, uint64_t serial, const os_txn *txn)
{
    static uint64_t order;
    s.pid      = getpid();
    s.order    = ++order;
    s.serial   = serial;
    s.sequence = txn ? txn->sequence : 0;
    s.instance = txn && txn->live ? serial : 0; // one admission per serial
    s.phase    = trace().phase;
    s.op       = op;
}
} // namespace

event_scope_t::event_scope_t(os_txn *t, const char *op, H5FD_mem_t type, haddr_t addr, size_t n,
                             bool closing) noexcept
    : txn(t)
{
    record([&] {
        auto event = &trace().events.emplace_back();
        index      = trace().events.size() - 1;
        stamp(*event, op, t ? t->info.serial : 0, t);
        if (t) {
            os_info(t, &event->before);
            event->flags = t->flags();
        }
        event->type    = type;
        event->address = addr;
        event->length  = n;
        event->closing = closing;
    });
}

void
event_scope_t::finish(int result, const std::byte *bytes) noexcept
{
    if (auto event = entry())
        record([&] {
            event->result = result;
            if (bytes && event->length)
                event->bytes.assign(bytes, bytes + event->length);
        });
}

event_scope_t::~event_scope_t()
{
    if (auto event = entry(); event && txn) {
        os_info(txn, &event->after);
        if (txn->live)
            event->instance = txn->info.serial;
    }
}

namespace {
class observed_t final : public object_store_t, public stage_observer_t, public bundle_store_t {
    object_store_t      &backend;
    uint64_t             serial;
    os_txn              *txn;
    std::vector<slice_t> pending;
    using kind_t   = immutable_kind_t;
    using input_t  = std::span<const std::byte>;
    using output_t = std::span<std::byte>;

    request_t *
    start(const char *op, std::string_view key, std::optional<kind_t> kind = {}, uint64_t offset = 0,
          uint64_t length = 0) noexcept
    {
        request_t *r = nullptr;
        record([&] {
            r = &trace().requests.emplace_back();
            stamp(*r, op, serial, txn);
            r->key    = key;
            r->kind   = kind;
            r->offset = offset;
            r->length = length;
        });
        return r;
    }

    template <class T>
    result_t<T>
    done(request_t *r, result_t<T> result, input_t range = {})
    {
        if (r)
            record([&] {
                r->threw = false;
                r->error = result ? errc_t::ok : result.error().code;
                if (!result)
                    return;
                if constexpr (std::is_same_v<T, put_receipt_t>)
                    r->receipt = *result;
                else if constexpr (std::is_same_v<T, object_meta_t>) {
                    r->length  = result->size;
                    r->version = result->version;
                }
                else if constexpr (std::is_same_v<T, ref_object_t>) {
                    r->bytes   = result->body;
                    r->length  = r->bytes.size();
                    r->version = result->version_token;
                }
                else if constexpr (std::is_same_v<T, bytes_t>) {
                    r->bytes  = *result;
                    r->length = result->size();
                }
                else if (!range.empty())
                    r->bytes.assign(range.begin(), range.end());
            });
        return result;
    }

  public:
    observed_t(object_store_t &b, uint64_t id, os_txn *t) : backend(b), serial(id), txn(t)
    {
    }
    void
    begin_pack() noexcept override
    {
        pending.clear();
    }
    void
    slice(uint64_t page, uint64_t offset, uint64_t size) noexcept override
    {
        record([&] { pending.push_back({page, offset, size}); });
    }
    bool
    checks_pack_size_on_get() const noexcept override
    {
        return backend.checks_pack_size_on_get();
    }
    bool
    allows_scoped_writer_gap() const noexcept override
    {
        return backend.allows_scoped_writer_gap();
    }
    store_capabilities_t
    capabilities() const noexcept override
    {
        return backend.capabilities();
    }
    bool
    uses_bundle() const noexcept override
    {
        return uses_node_bundle(backend);
    }
    bool
    bundle_readback() const noexcept override
    {
        return backend.full_creation_readback();
    }
    bool
    full_creation_readback() const noexcept override
    {
        // Keep the ledger stat visible in the trace. Fault injection still runs in put_immutable.
        return !trace().enabled && backend.full_creation_readback();
    }
    bool
    accepts_recovery(const journal_binding_t &binding, const journal_intent_t &intent) override
    {
        return backend.accepts_recovery(binding, intent);
    }

    result_t<put_receipt_t>
    put_immutable(kind_t kind, std::string_view id, input_t data) override
    {
        auto r = start("put_immutable", id, kind, 0, data.size());
        if (r)
            record([&] {
                if (kind == kind_t::pack)
                    r->slices = std::move(pending);
                r->bytes.assign(data.begin(), data.end());
            });
        if (take(fault_t::engine_throw, serial))
            throw std::bad_alloc();
        auto fault = kind == kind_t::pack   ? fault_t::pack
                     : kind == kind_t::node ? fault_t::node
                                            : fault_t::commit;
        if (take(fault, serial))
            return done<put_receipt_t>(r, std::unexpected(error_t{errc_t::io_error, "injected"}));
        auto result = backend.put_immutable(kind, id, data);
        if (result && take(fault_t::receipt_size, serial))
            ++result->size;
        if (result && take(fault_t::receipt_digest, serial))
            result->sha256[0] ^= 1;
        return done(r, std::move(result));
    }
    result_t<object_meta_t>
    stat_immutable(kind_t k, std::string_view id) override
    {
        auto r = start("stat_immutable", id, k);
        return done(r, backend.stat_immutable(k, id));
    }
    result_t<bytes_t>
    get_immutable(kind_t k, std::string_view id, uint64_t max) override
    {
        auto r = start("get_immutable", id, k);
        if (r)
            r->max_size = max;
        return done(r, backend.get_immutable(k, id, max));
    }
    result_t<void>
    get_immutable_range(kind_t k, std::string_view id, uint64_t off, output_t out) override
    {
        auto r = start("get_immutable_range", id, k, off, out.size());
        return done(r, backend.get_immutable_range(k, id, off, out), out);
    }
    result_t<void>
    get_checked_pack_range(std::string_view id, uint64_t checked_size, uint64_t off, output_t out) override
    {
        auto r = start("get_immutable_range", id, kind_t::pack, off, out.size());
        return done(r, backend.get_checked_pack_range(id, checked_size, off, out), out);
    }
    result_t<object_meta_t>
    stat_external(const external_ref_t &ext) override
    {
        auto r = start("stat_external", ext.key);
        if (r)
            record([&] { r->requested_version = ext.version; });
        return done(r, backend.stat_external(ext));
    }
    result_t<void>
    get_external_range(const external_ref_t &ext, uint64_t off, output_t out) override
    {
        auto r = start("get_external_range", ext.key, {}, off, out.size());
        if (r)
            record([&] { r->requested_version = ext.version; });
        if (take(fault_t::base_throw, serial))
            throw std::bad_alloc();
        if (take(fault_t::base_error, serial))
            return done<void>(r, std::unexpected(error_t{errc_t::io_error, "injected"}));
        return done(r, backend.get_external_range(ext, off, out), out);
    }
    result_t<ref_object_t>
    get_ref(std::string_view branch) override
    {
        if (trace().before_ref)
            trace().before_ref(txn);
        auto r = start("get_ref", branch);
        return done(r, backend.get_ref(branch));
    }
    put_ref_result_t
    put_ref(std::string_view branch, input_t body, const ref_condition_t &cond) override
    {
        auto r = start("put_ref", branch, {}, 0, body.size());
        if (r)
            record([&] {
                r->condition = cond;
                r->bytes.assign(body.begin(), body.end());
            });
        if (trace().before_ref)
            trace().before_ref(txn);
        auto result = take(fault_t::ref_drop, serial)
                          ? put_ref_result_t{cas_outcome_t::unknown, errc_t::uncertain, {}, {}}
                          : backend.put_ref(branch, body, cond);
        if (take(fault_t::ref_throw, serial))
            throw std::bad_alloc();
        if (take(fault_t::ref_unknown, serial))
            result = {cas_outcome_t::unknown, errc_t::uncertain, {}, {}};
        if (r)
            record([&] {
                r->threw   = false;
                r->outcome = result.outcome;
                r->error   = result.err;
                r->version = result.version_token;
            });
        return result;
    }
};
} // namespace

std::unique_ptr<object_store_t>
observe(object_store_t &backend, uint64_t serial)
{
    return std::make_unique<observed_t>(backend, serial, nullptr);
}
std::unique_ptr<object_store_t>
observe_txn(os_txn &t)
{
    return std::make_unique<observed_t>(*t.store->backend, t.info.serial, &t);
}
} // namespace objstore::native_test
