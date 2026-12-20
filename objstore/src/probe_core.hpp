#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "objstore_probe.h"

struct objstore_probe_txn {
    uint64_t         serial = 0;
    std::atomic<int> fapl_borrows{0};
    std::atomic<int> attachments{0};
    std::mutex       mu;                 // guards bound_name
    std::string      bound_name;         // set by the first successful open
    bool             sticky_set = false; // guarded by mu
    std::string      sticky_cb;
    uint64_t         sticky_seq = 0;
};

namespace objstore::probe {

using record_t = objstore_probe_trace_record_t;

// No C++ exception may cross an extern "C" function or an HDF5 callback.
template <class R, class F>
R
c_guard(R fail, F &&fn) noexcept
{
    try {
        return fn();
    }
    catch (...) {
        return fail;
    }
}

template <class F>
void
c_guard_void(F &&fn) noexcept
{
    try {
        fn();
    }
    catch (...) {
    }
}

// One counter shared by transactions and txn-less read-only opens, so a
// serial is never reused across either kind.
uint64_t next_serial();
uint64_t next_instance_id();

record_t make_record(const char *callback);
uint64_t trace_append(record_t rec); // assigns and returns seq; may throw
// As trace_append, but drops the record on failure and then returns 0.
uint64_t trace_append_noexcept(const record_t &rec) noexcept;
// True exactly when the armed fault fires for this call of `callback`.
bool fault_hit(const char *callback, int closing = -1);
bool txn_is_live(const objstore_probe_txn *txn);
// Live check and serial read under one lock; false (serial untouched) when not live.
bool txn_live_serial(const objstore_probe_txn *txn, uint64_t &serial);

int txn_free_unguarded(objstore_probe_txn *txn);
int trace_write_jsonl_unguarded(const char *path);

// Counter-change events; callback is e.g. "attach_inc". Takes the serial, not
// the transaction: the caller may have dropped the last count already.
void txn_event(uint64_t txn_serial, const char *callback, uint64_t instance_id, int new_count) noexcept;

} // namespace objstore::probe
