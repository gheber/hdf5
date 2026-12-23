#pragma once
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
#include <vector>
#include "objstore/engine.hpp"
#include "objstore_vfd.h"
#include <H5FDdevelop.h>
#ifdef OBJSTORE_WITH_S3
#include "../store/s3_transport.hpp"
#endif

namespace objstore::native_test {
#ifdef OBJSTORE_WITH_S3
m7_s3::http_sink_t set_s3_http_sink(m7_s3::http_sink_t sink) noexcept;
#endif
using bytes_t = std::vector<std::byte>;
struct stamp_t {
    // order merges the two streams. sequence follows the per-transaction
    // set_eoa/read/write/flush/truncate counter used by first_failure.
    uint64_t    pid{}, order{}, serial{}, instance{}, sequence{};
    std::string phase, op;
};
struct event_t : stamp_t {
    os_info_t   before{}, after{};
    uint64_t    peer{}; // other transaction for cmp
    unsigned    flags{};
    H5FD_mem_t  type = H5FD_MEM_DEFAULT;
    haddr_t     address{};
    size_t      length{};
    bool        closing{}, discarded{};
    int         result = -1;
    bytes_t     bytes;
    std::string name;
};
struct slice_t {
    uint64_t page, offset, size;
};
struct request_t : stamp_t {
    std::optional<immutable_kind_t> kind;
    std::string                     key, version, requested_version;
    uint64_t                        offset{}, length{}, max_size{};
    bytes_t                         bytes;
    std::optional<ref_condition_t>  condition;
    std::optional<put_receipt_t>    receipt;
    std::optional<cas_outcome_t>    outcome;
    errc_t                          error = errc_t::io_error;
    bool                            threw = true;
    std::vector<slice_t>            slices; // physical pack id is key; order identifies submission
};
enum class fault_t {
    none,
    write,
    flush,
    truncate,
    closing_flush,
    closing_truncate,
    intent,
    eoa_low,
    eoa_high,
    pack,
    node,
    commit,
    receipt_size,
    receipt_digest,
    engine_throw,
    base_error,
    base_throw,
    wrong_name,
    wrong_mode,
    ref_drop,
    ref_unknown,
    ref_throw
};
// Serialized, process-local. Reset only between runs. Faults are one-shot,
// independent of enabled. Zero target matches any transaction.
struct trace_t {
    bool                   enabled = false, lost = false, dichotomy = false;
    fault_t                fault = fault_t::none;
    uint64_t               target{};
    std::string            phase;
    std::vector<event_t>   events;
    std::vector<request_t> requests;
    void (*before_ref)(os_txn_t *) = nullptr;
};
trace_t                        &trace() noexcept;
std::unique_ptr<object_store_t> observe(object_store_t &backend, uint64_t serial = 0);
// Direct callbacks for filtered arguments. READY becomes FAILED (never eligible).
// For synthetic files call cls->close(file) before publish_synthetic or abort.
// For ACTIVE files never call cls->close: use os_close, as in production.
struct callbacks_t {
    const H5FD_class_t *cls;
    H5FD_t             *file;
};
callbacks_t      callbacks(os_txn_t *t) noexcept;
publish_result_t publish_synthetic(os_txn_t *t);
} // namespace objstore::native_test
#endif
