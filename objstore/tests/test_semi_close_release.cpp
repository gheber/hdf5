#include "common.hpp"

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    auto  path = tmp_path("semi_close");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);

    hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    CHECK(f >= 0);
    hid_t g = H5Gcreate2(f, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0);
    H5Pclose(fapl); // the file keeps its own copy of the FAPL; borrows must reach 0 below
    objstore_probe_trace_clear();

    herr_t rc1 = H5Fclose(f);
    std::fprintf(stderr, "OBSERVATION: H5Fclose #1 with open group -> %d, file id valid=%d\n", (int)rc1,
                 (int)H5Iis_valid(f));
    CHECK(rc1 < 0);
    H5Eclear2(H5E_DEFAULT);
    CHECK(count_cb(trace(), "close") == 0);
    CHECK(objstore_probe_txn_attachments(txn) == 1);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_BUSY);

    CHECK(H5Gclose(g) >= 0);
    CHECK(count_cb(trace(), "close") == 0); // closing the last child does not release the VFD
    CHECK(H5Iis_valid(f) > 0);

    int    attempts = 1;
    herr_t rc       = -1;
    while (rc < 0 && attempts < 3) {
        ++attempts;
        rc = H5Fclose(f);
        std::fprintf(stderr, "OBSERVATION: H5Fclose #%d after group closed -> %d\n", attempts, (int)rc);
    }
    CHECK(rc >= 0 && attempts <= 3);
    CHECK(count_cb(trace(), "close") == 1);
    CHECK(objstore_probe_txn_attachments(txn) == 0);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    // OBSERVATION: the sequence that released the VFD was: H5Fcreate, H5Gcreate2, H5Fclose
    // (fails, file ID stays valid), H5Gclose, H5Fclose (succeeds, VFD close runs). Two
    // H5Fclose calls in total; the first one never releases anything while a child is open.
    CHECK(attempts == 2);
    ::unlink(path.c_str());
    return 0;
}
