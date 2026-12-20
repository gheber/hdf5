#include "H5FDdevelop.h"
#include "common.hpp"

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    auto  path = tmp_path("fapl_counts");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);
    std::fprintf(stderr, "borrows after setter: %d\n", objstore_probe_txn_fapl_borrows(txn));
    const int base = objstore_probe_txn_fapl_borrows(txn);
    CHECK(base >= 1); // the FAPL itself holds one; H5Pset_driver may hold more transiently

    hid_t copy = H5Pcopy(fapl);
    CHECK(copy >= 0);
    CHECK(objstore_probe_txn_fapl_borrows(txn) == base + 1);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_BUSY);

    CHECK(H5Pclose(copy) >= 0);
    CHECK(objstore_probe_txn_fapl_borrows(txn) == base);

    // Attachment: open a file, free must be busy even after the FAPL is gone.
    hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    CHECK(f >= 0);
    CHECK(objstore_probe_txn_attachments(txn) == 1);
    std::fprintf(stderr, "borrows with open file: %d\n", objstore_probe_txn_fapl_borrows(txn));
    CHECK(H5Pclose(fapl) >= 0);
    std::fprintf(stderr, "borrows after closing user FAPL, file open: %d\n",
                 objstore_probe_txn_fapl_borrows(txn));
    // OBSERVATION: once the user FAPL is closed the open file holds no FAPL borrow at all (the
    // file object keeps only the txn pointer), so this free is busy on the attachment alone.
    CHECK(objstore_probe_txn_fapl_borrows(txn) == 0);
    CHECK(objstore_probe_txn_attachments(txn) == 1);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_BUSY);
    CHECK(H5Fclose(f) >= 0);
    CHECK(objstore_probe_txn_attachments(txn) == 0);
    CHECK(objstore_probe_txn_fapl_borrows(txn) == 0);

    // Every increment and decrement is in the trace.
    auto t = trace();
    CHECK(count_cb(t, "attach_inc") == 1 && count_cb(t, "attach_dec") == 1);
    CHECK(count_cb(t, "fapl_copy") >= 2 && count_cb(t, "fapl_free") >= 2);
    CHECK(count_cb(t, "fapl_copy") == count_cb(t, "fapl_free"));
    dump_trace();

    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_INVALID); // already freed
    // Freed handle: accessors return their sentinels instead of dereferencing it.
    CHECK(objstore_probe_txn_serial(txn) == OBJSTORE_PROBE_NA);
    CHECK(objstore_probe_txn_fapl_borrows(txn) == -1);
    CHECK(objstore_probe_txn_attachments(txn) == -1);

    // Same state through the public VFD API: borrow count 0, attachment count 1.
    {
        auto *t2 = objstore_probe_txn_create();
        hid_t p2 = H5Pcreate(H5P_FILE_ACCESS);
        CHECK(H5Pset_fapl_objstore_probe(p2, t2) >= 0);
        H5FD_t *vf = H5FDopen(path.c_str(), H5F_ACC_RDWR | H5F_ACC_CREAT, p2, HADDR_MAX);
        CHECK(vf);
        CHECK(H5Pclose(p2) >= 0);
        CHECK(objstore_probe_txn_fapl_borrows(t2) == 0);
        CHECK(objstore_probe_txn_attachments(t2) == 1);
        CHECK(objstore_probe_txn_free(t2) == OBJSTORE_PROBE_BUSY);
        CHECK(H5FDclose(vf) >= 0);
        CHECK(objstore_probe_txn_attachments(t2) == 0);
        CHECK(objstore_probe_txn_free(t2) == OBJSTORE_PROBE_OK);
    }
    ::unlink(path.c_str());
    return 0;
}
