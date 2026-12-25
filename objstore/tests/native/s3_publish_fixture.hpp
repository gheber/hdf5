#pragma once

#include <array>

#include "native.hpp"
#include "store_test_common.hpp"

namespace objstore_test {
constexpr hsize_t count = 8192, first = 3000, changed = 73;
using values_t = std::array<int, count>;

inline std::string
tip(std::span<const std::byte> body)
{
    return objstore::format_hex64(objstore::decode_ref(body).value().tip_commit_id);
}

inline std::string
publish(os_txn_t *txn)
{
    CHECK(os_decide(txn, 1) == OS_OK && os_publish(txn) == OS_OK);
    os_info_t info{};
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
    CHECK(os_free(&txn) == OS_OK);
    return info.attempted;
}

inline os_txn_t *
closed_file(os_store_t &store, const char *branch, bool writing, bool forked, int replacement = -42,
            int visible = -42)
{
    os_txn_t       *txn  = nullptr;
    const os_mode_t mode = writing ? OS_UPDATE : (store.read_only ? OS_COMMIT : OS_BRANCH);
    CHECK(os_begin(&store, mode, branch, nullptr, "native.h5", 1, &txn) == OS_OK);
    hid_t p = H5Pcreate(H5P_FILE_ACCESS), file = -1;
    CHECK(H5Pset_fapl_objstore(p, txn) >= 0);
    if (writing && !forked) {
        // Only the empty genesis needs creation. Keep os_open's zero-EOF refusal intact.
        CHECK(native_fapl(p, txn) && !txn->info.eof);
        txn->info.state = OS_OPENING;
        txn->creating = txn->armed = true;
        file                       = H5Fcreate("native.h5", H5F_ACC_TRUNC, H5P_DEFAULT, p);
        txn->creating              = false;
        CHECK(file >= 0 && !txn->armed && txn->info.attachments == 1 && !txn->info.veto);
        txn->primary    = file;
        txn->info.state = OS_ACTIVE;
    }
    else
        CHECK(os_open(txn, p, &file) == OS_OK);
    CHECK(H5Pclose(p) >= 0);
    values_t values{};
    hid_t    space = H5Screate_simple(1, &count, nullptr);
    CHECK(space >= 0);
    if (writing && !forked) {
        hid_t d = H5Dcreate2(file, "values", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        for (size_t i = 0; i < count; ++i)
            values[i] = int(i) + 1;
        CHECK(d >= 0 && H5Dwrite(d, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
        CHECK(H5Dclose(d) >= 0);
    }
    else {
        hid_t d = H5Dopen2(file, "values", H5P_DEFAULT);
        CHECK(d >= 0);
        if (writing) {
            hid_t mem = H5Screate_simple(1, &changed, nullptr);
            CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, &first, nullptr, &changed, nullptr) >= 0);
            values.fill(replacement);
            CHECK(H5Dwrite(d, H5T_NATIVE_INT, mem, space, H5P_DEFAULT, values.data()) >= 0);
            CHECK(H5Sclose(mem) >= 0);
        }
        else {
            CHECK(H5Dread(d, H5T_NATIVE_INT, space, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
            for (size_t i = 0; i < count; ++i)
                CHECK(values[i] == (forked && i >= first && i < first + changed ? visible : int(i) + 1));
            std::printf("%s pin=%s verified %zu values\n", branch, txn->info.pin, values.size());
        }
        CHECK(H5Dclose(d) >= 0);
    }
    CHECK(H5Sclose(space) >= 0 && os_close(txn) == OS_OK);
    return txn;
}

inline std::string
access_file(os_store_t &store, const char *branch, bool writing, bool forked, int replacement = -42,
            int visible = -42)
{
    auto *txn = closed_file(store, branch, writing, forked, replacement, visible);
    if (writing)
        return publish(txn);
    std::string pin = txn->info.pin;
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
    return pin;
}
} // namespace objstore_test
