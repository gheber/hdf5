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

// One counter shared by transactions and txn-less read-only opens, so a
// serial is never reused across either kind.
uint64_t next_serial();
uint64_t next_instance_id();

record_t make_record(const char *callback);
uint64_t trace_append(record_t rec); // assigns and returns seq
// True exactly when the armed fault fires for this call of `callback`.
bool fault_hit(const char *callback, int closing = -1);
bool txn_is_live(const objstore_probe_txn *txn);

// Counter-change events; callback is e.g. "fapl_borrow_inc".
void txn_event(const objstore_probe_txn *txn, const char *callback, uint64_t instance_id, int new_count);

} // namespace objstore::probe
