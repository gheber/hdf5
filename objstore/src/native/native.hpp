#pragma once

#include <cstring>
#include <memory>
#include <string>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore_vfd.h"

struct os_store {
    std::unique_ptr<objstore::local_store_t> backend;
    uint64_t users = 0;
};

template <size_t N>
inline void save_text(char (&dest)[N], std::string_view text) noexcept
{
    const auto len = std::min(N - 1, text.size());
    if (len)
        std::memcpy(dest, text.data(), len);
    dest[len] = '\0';
}

struct os_txn {
    os_store *store;
    os_mode_t mode;
    std::string name, branch;
    objstore::sha256_t pin{};
    std::unique_ptr<objstore::session_t> session;
    os_info_t info{};
    hid_t primary = H5I_INVALID_HID;
    uint64_t sequence = 0;
    bool armed = false, damaged = false, detached_cleanly = false;
    bool validity_pending = false;
    std::optional<herr_t> first_close;

    unsigned flags() const noexcept { return mode == OS_UPDATE ? H5F_ACC_RDWR : H5F_ACC_RDONLY; }
    bool attached() const noexcept { return primary >= 0 || info.attachments; }
    void sizes() noexcept
    {
        if (session && !damaged) {
            info.eoa = session->eoa();
            info.eof = session->eof();
        }
    }
    os_result_t fail(os_result_t result = OS_ERROR) noexcept
    {
        info.veto = 1;
        info.state = OS_FAILED;
        return result;
    }
    void diagnose(std::string_view code, std::string_view reason) noexcept
    {
        if (!info.first_failure) {
            save_text(info.code, code);
            save_text(info.reason, reason);
        }
    }
    void exception() noexcept
    {
        damaged = true;
        info.veto = 1;
        diagnose("exception", "exception");
    }
};

bool native_fapl(hid_t fapl, const os_txn *t) noexcept;
