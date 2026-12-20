#include "probe_core.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

namespace objstore::probe {
namespace {

struct state_t {
    std::mutex            mu;
    std::vector<record_t> trace;
    uint64_t              seq = 0;
    std::string           fault_cb;
    uint64_t              fault_remaining = 0; // 0 = disarmed
    int                   fault_closing   = -1;
    std::map<const objstore_probe_txn *, std::unique_ptr<objstore_probe_txn>> txns;
};

state_t &
st()
{
    static state_t s;
    return s;
}

std::atomic<uint64_t> g_serial{0};
std::atomic<uint64_t> g_instance{0};

} // namespace

uint64_t
next_serial()
{
    return ++g_serial;
}
uint64_t
next_instance_id()
{
    return ++g_instance;
}

record_t
make_record(const char *callback)
{
    record_t r;
    std::memset(&r, 0, sizeof r);
    std::snprintf(r.callback, sizeof r.callback, "%s", callback);
    r.mem_type = -1;
    r.closing  = -1;
    r.addr = r.size = r.aux = OBJSTORE_PROBE_NA;
    r.txn_serial            = OBJSTORE_PROBE_NA;
    r.eoa_before = r.eoa_after = r.eof_before = r.eof_after = OBJSTORE_PROBE_NA;
    return r;
}

uint64_t
trace_append(record_t rec)
{
    auto           &s = st();
    std::lock_guard lk(s.mu);
    rec.seq = ++s.seq;
    s.trace.push_back(rec);
    return rec.seq;
}

uint64_t
trace_append_noexcept(const record_t &rec) noexcept
{
    try {
        return trace_append(rec);
    }
    catch (...) {
        return 0;
    }
}

bool
fault_hit(const char *callback, int closing)
{
    auto           &s = st();
    std::lock_guard lk(s.mu);
    if (s.fault_remaining == 0 || s.fault_cb != callback)
        return false;
    if (s.fault_closing >= 0 && s.fault_closing != closing)
        return false;
    return --s.fault_remaining == 0;
}

bool
txn_is_live(const objstore_probe_txn *txn)
{
    auto           &s = st();
    std::lock_guard lk(s.mu);
    return s.txns.find(txn) != s.txns.end();
}

bool
txn_live_serial(const objstore_probe_txn *txn, uint64_t &serial)
{
    auto           &s = st();
    std::lock_guard lk(s.mu);
    auto            it = s.txns.find(txn);
    if (it == s.txns.end())
        return false;
    serial = it->second->serial;
    return true;
}

void
txn_event(uint64_t txn_serial, const char *callback, uint64_t instance_id, int new_count) noexcept
{
    auto r        = make_record(callback);
    r.instance_id = instance_id;
    r.txn_serial  = txn_serial;
    r.aux         = static_cast<uint64_t>(new_count);
    trace_append_noexcept(r);
}

int
txn_free_unguarded(objstore_probe_txn_t *txn)
{
    auto    &s      = st();
    int      rc     = OBJSTORE_PROBE_INVALID;
    uint64_t serial = OBJSTORE_PROBE_NA;
    {
        std::lock_guard lk(s.mu);
        auto            it = s.txns.find(txn);
        if (it == s.txns.end())
            return OBJSTORE_PROBE_INVALID;
        serial = it->second->serial;
        if (it->second->fapl_borrows.load() != 0 || it->second->attachments.load() != 0)
            rc = OBJSTORE_PROBE_BUSY;
        else {
            s.txns.erase(it);
            rc = OBJSTORE_PROBE_OK;
        }
    }
    auto r       = make_record("txn_free");
    r.txn_serial = serial;
    r.status     = rc;
    trace_append_noexcept(r);
    return rc;
}

int
trace_write_jsonl_unguarded(const char *path)
{
    auto           &s = st();
    std::lock_guard lk(s.mu);
    FILE           *f = std::fopen(path, "w");
    if (!f)
        return 1;
    auto num = [](uint64_t v) { return v == OBJSTORE_PROBE_NA ? -1LL : static_cast<long long>(v); };
    for (const auto &r : s.trace)
        std::fprintf(f,
                     "{\"seq\":%llu,\"callback\":\"%s\",\"instance\":%llu,\"txn_serial\":%lld,"
                     "\"mem_type\":%d,\"addr\":%lld,\"size\":%lld,\"closing\":%d,"
                     "\"eoa_before\":%lld,\"eoa_after\":%lld,\"eof_before\":%lld,\"eof_after\":%lld,"
                     "\"status\":%d,\"aux\":%lld}\n",
                     static_cast<unsigned long long>(r.seq), r.callback,
                     static_cast<unsigned long long>(r.instance_id), num(r.txn_serial), r.mem_type,
                     num(r.addr), num(r.size), r.closing, num(r.eoa_before), num(r.eoa_after),
                     num(r.eof_before), num(r.eof_after), r.status, num(r.aux));
    return std::fclose(f) == 0 ? 0 : 1;
}

} // namespace objstore::probe

using namespace objstore::probe;

extern "C" {

objstore_probe_txn_t *
objstore_probe_txn_create(void)
{
    return c_guard<objstore_probe_txn_t *>(nullptr, [] {
        auto t    = std::make_unique<objstore_probe_txn>();
        t->serial = next_serial();
        auto *raw = t.get();
        {
            auto           &s = st();
            std::lock_guard lk(s.mu);
            s.txns.emplace(raw, std::move(t));
        }
        auto r       = make_record("txn_create");
        r.txn_serial = raw->serial;
        r.status     = 0;
        trace_append_noexcept(r);
        return raw;
    });
}

int
objstore_probe_txn_free(objstore_probe_txn_t *txn)
{
    return c_guard<int>(OBJSTORE_PROBE_INVALID, [txn] { return txn_free_unguarded(txn); });
}

uint64_t
objstore_probe_txn_serial(const objstore_probe_txn_t *t)
{
    return c_guard<uint64_t>(OBJSTORE_PROBE_NA, [t] {
        uint64_t serial = OBJSTORE_PROBE_NA;
        return txn_live_serial(t, serial) ? serial : OBJSTORE_PROBE_NA;
    });
}
int
objstore_probe_txn_fapl_borrows(const objstore_probe_txn_t *t)
{
    return c_guard<int>(-1, [t] {
        auto           &s = st();
        std::lock_guard lk(s.mu);
        auto            it = s.txns.find(t);
        return it == s.txns.end() ? -1 : it->second->fapl_borrows.load();
    });
}
int
objstore_probe_txn_attachments(const objstore_probe_txn_t *t)
{
    return c_guard<int>(-1, [t] {
        auto           &s = st();
        std::lock_guard lk(s.mu);
        auto            it = s.txns.find(t);
        return it == s.txns.end() ? -1 : it->second->attachments.load();
    });
}

size_t
objstore_probe_trace_size(void)
{
    return c_guard<size_t>(0, [] {
        auto           &s = st();
        std::lock_guard lk(s.mu);
        return s.trace.size();
    });
}

int
objstore_probe_trace_get(size_t index, objstore_probe_trace_record_t *out)
{
    return c_guard<int>(1, [&] {
        auto           &s = st();
        std::lock_guard lk(s.mu);
        if (!out || index >= s.trace.size())
            return 1;
        *out = s.trace[index];
        return 0;
    });
}

void
objstore_probe_trace_clear(void)
{
    c_guard_void([] {
        auto           &s = st();
        std::lock_guard lk(s.mu);
        s.trace.clear();
    });
}

int
objstore_probe_trace_write_jsonl(const char *path)
{
    return c_guard<int>(1, [path] { return trace_write_jsonl_unguarded(path); });
}

int
objstore_probe_fault_set_closing(const char *callback, uint64_t nth, int closing_filter)
{
    return c_guard<int>(1, [&] {
        if (!callback || nth == 0 || closing_filter < -1 || closing_filter > 1)
            return 1;
        auto           &s = st();
        std::lock_guard lk(s.mu);
        s.fault_cb        = callback;
        s.fault_remaining = nth;
        s.fault_closing   = closing_filter;
        return 0;
    });
}

int
objstore_probe_fault_set(const char *callback, uint64_t nth)
{
    return objstore_probe_fault_set_closing(callback, nth, -1);
}

int
objstore_probe_txn_sticky_error(const objstore_probe_txn_t *txn, char *callback, size_t callback_cap,
                                uint64_t *seq)
{
    return c_guard<int>(-1, [&] {
        if (!txn || !txn_is_live(txn))
            return -1;
        auto           *t = const_cast<objstore_probe_txn *>(txn); // only the mutex is taken
        std::lock_guard lk(t->mu);
        if (!t->sticky_set)
            return 0;
        if (callback && callback_cap) {
            std::snprintf(callback, callback_cap, "%s", t->sticky_cb.c_str());
        }
        if (seq)
            *seq = t->sticky_seq;
        return 1;
    });
}

void
objstore_probe_fault_clear(void)
{
    c_guard_void([] {
        auto           &s = st();
        std::lock_guard lk(s.mu);
        s.fault_cb.clear();
        s.fault_remaining = 0;
        s.fault_closing   = -1;
    });
}

} // extern "C"
