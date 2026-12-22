#pragma once

#include <cstring>
#include <memory>
#include <string>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore/routing_store.hpp"
#include "objstore_vfd.h"
#include "native_hooks.hpp"

// Members are destroyed in reverse order: a routed backend goes before the stores it borrows.
struct os_store {
    std::unique_ptr<objstore::object_store_t>  source;  // Read-only S3 half of a routed store.
    std::unique_ptr<objstore::object_store_t>  local;   // Local half of a routed store.
    std::unique_ptr<objstore::object_store_t>  backend; // What sessions use; may borrow the two above.
    std::unique_ptr<objstore::local_journal_t> journal;
    uint64_t                                   users     = 0;
    bool                                       read_only = false; // S3-backed: exact commits only.
};

template <size_t N>
inline void
save_text(char (&dest)[N], std::string_view text) noexcept
{
    const auto len = std::min(N - 1, text.size());
    if (len)
        std::memcpy(dest, text.data(), len);
    dest[len] = '\0';
}

struct os_txn {
    os_store          *store;
    os_mode_t          mode;
    std::string        name, branch;
    objstore::sha256_t pin{};
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    std::unique_ptr<objstore::object_store_t> observer;
    H5FD_t                                   *live      = nullptr;
    bool                                      creating  = false;
    bool                                      synthetic = false, dichotomy = false;
#endif
    objstore::object_store_t &
    backend() noexcept
    {
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        return *observer;
#else
        return *store->backend;
#endif
    }
    std::unique_ptr<objstore::session_t> session;
    objstore::id128_t                    fork_op{};
    std::optional<objstore::sha256_t>    fork_digest;
    os_info_t                            info{};
    hid_t                                primary  = H5I_INVALID_HID;
    uint64_t                             sequence = 0;
    bool                                 armed = false, damaged = false, detached_cleanly = false;
    bool                                 validity_pending = false, closing_primary = false;
    bool                                 recovering = false;
    std::optional<herr_t>                first_close;

    unsigned
    flags() const noexcept
    {
        return mode == OS_UPDATE ? H5F_ACC_RDWR : H5F_ACC_RDONLY;
    }
    bool
    attached() const noexcept
    {
        return primary >= 0 || info.attachments;
    }
    void
    sizes() noexcept
    {
        if (session && !damaged) {
            info.eoa = session->eoa();
            info.eof = session->eof();
        }
    }
    os_result_t
    fail(os_result_t result = OS_ERROR) noexcept
    {
        info.veto  = 1;
        info.state = OS_FAILED;
        return result;
    }
    void
    diagnose(std::string_view code, std::string_view reason) noexcept
    {
        if (!info.first_failure) {
            save_text(info.code, code);
            save_text(info.reason, reason);
        }
    }
    void
    exception() noexcept
    {
        damaged   = true;
        info.veto = 1;
        diagnose("exception", "exception");
    }
};

bool native_fapl(hid_t fapl, const os_txn *t) noexcept;

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
namespace nt = objstore::native_test;
namespace objstore::native_test {
bool                            take(fault_t fault, uint64_t serial) noexcept;
std::unique_ptr<object_store_t> observe_txn(os_txn &t);
struct event_scope_t {
    os_txn *txn;
    // Nested callbacks can reallocate the event vector.
    std::optional<size_t> index;
    event_t *
    entry() noexcept
    {
        return index ? &trace().events[*index] : nullptr;
    }
    event_scope_t(os_txn *t, const char *op, H5FD_mem_t type = H5FD_MEM_DEFAULT, haddr_t addr = 0,
                  size_t n = 0, bool closing = false) noexcept;
    ~event_scope_t();
    void finish(int result, const std::byte *bytes = nullptr) noexcept;
};
} // namespace objstore::native_test
#endif
