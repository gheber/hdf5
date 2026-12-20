#include "common.hpp"

static void
print_stack(const char *label)
{
    std::fprintf(stderr, "--- HDF5 error stack (%s) ---\n", label);
    H5Ewalk2(
        H5E_DEFAULT, H5E_WALK_DOWNWARD,
        [](unsigned n, const H5E_error2_t *e, void *) -> herr_t {
            std::fprintf(stderr, "  %u: %s: %s\n", n, e->func_name, e->desc);
            return 0;
        },
        nullptr);
}

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    auto  path = tmp_path("close_degree");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);

    H5F_close_degree_t d = H5F_CLOSE_DEFAULT;
    CHECK(H5Pget_fclose_degree(fapl, &d) >= 0 && d == H5F_CLOSE_SEMI);

    // WEAK set explicitly after the setter: open must refuse.
    CHECK(H5Pset_fclose_degree(fapl, H5F_CLOSE_WEAK) >= 0);
    objstore_probe_trace_clear();
    hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    CHECK(f < 0);
    print_stack("WEAK rejected by open");
    auto t  = trace();
    int  io = find_cb(t, "open");
    CHECK(io >= 0 && t[io].status == -1);
    CHECK(objstore_probe_txn_attachments(txn) == 0);
    CHECK(count_cb(t, "close") == 0);
    CHECK(::access(path.c_str(), F_OK) != 0); // no file was created by the rejected open
    H5Eclear2(H5E_DEFAULT);

    // Observation: what HDF5 does when WEAK is in the FAPL and the class says SEMI,
    // with our enforcement switched off. The H5Pget_fclose_degree value the driver
    // sees at open is recorded in the log; the file's own degree is read back.
    objstore_probe_set_enforce_close_degree(0);
    objstore_probe_trace_clear();
    f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    std::fprintf(stderr, "OBSERVATION: enforcement off, WEAK FAPL: H5Fcreate -> %lld\n", (long long)f);
    if (f >= 0) {
        hid_t              used = H5Fget_access_plist(f);
        H5F_close_degree_t got  = H5F_CLOSE_DEFAULT;
        H5Pget_fclose_degree(used, &got);
        std::fprintf(stderr, "OBSERVATION: file's effective close degree = %d (SEMI=%d WEAK=%d)\n", (int)got,
                     (int)H5F_CLOSE_SEMI, (int)H5F_CLOSE_WEAK);
        H5Pclose(used);
        hid_t  g  = H5Gcreate2(f, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        herr_t rc = H5Fclose(f);
        std::fprintf(stderr, "OBSERVATION: H5Fclose with open group -> %d; group id still valid: %d\n",
                     (int)rc, (int)H5Iis_valid(g));
        if (H5Iis_valid(g) > 0)
            H5Gclose(g);
    }
    dump_trace();
    objstore_probe_set_enforce_close_degree(1);
    H5Eclear2(H5E_DEFAULT);

    // With SEMI (the setter's value): H5Fclose with an open object must fail and the
    // VFD close must not run until the object is closed.
    CHECK(H5Pset_fclose_degree(fapl, H5F_CLOSE_SEMI) >= 0);
    objstore_probe_trace_clear();
    f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    CHECK(f >= 0);
    // OBSERVATION: H5Fcreate(TRUNC) first makes a tentative RDWR open and close to detect a
    // file that is already open, so the trace holds two opens and one close at this point.
    CHECK(count_cb(trace(), "open") == 2 && count_cb(trace(), "close") == 1);
    hid_t g = H5Gcreate2(f, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0);
    herr_t rc = H5Fclose(f);
    std::fprintf(stderr, "OBSERVATION: SEMI H5Fclose with open group -> %d\n", (int)rc);
    CHECK(rc < 0);
    print_stack("SEMI close with open object");
    H5Eclear2(H5E_DEFAULT);
    CHECK(count_cb(trace(), "close") == 1); // still only the tentative one
    CHECK(objstore_probe_txn_attachments(txn) == 1);
    CHECK(H5Gclose(g) >= 0);
    // OBSERVATION slot: whether the file closed when the last object closed is
    // asserted below from the trace, not assumed.
    std::fprintf(stderr, "after H5Gclose: close calls=%d attachments=%d\n", count_cb(trace(), "close"),
                 objstore_probe_txn_attachments(txn));
    // OBSERVATION: the failed H5Fclose leaves the file ID valid and the VFD open, even after
    // the last object closes. Only a second H5Fclose runs the VFD close.
    CHECK(H5Iis_valid(f) > 0);
    CHECK(count_cb(trace(), "close") == 1 && objstore_probe_txn_attachments(txn) == 1);
    CHECK(H5Fclose(f) >= 0);
    CHECK(count_cb(trace(), "close") == 2 && objstore_probe_txn_attachments(txn) == 0);
    dump_trace();

    H5Pclose(fapl);
    int fr = objstore_probe_txn_free(txn);
    std::fprintf(stderr, "txn_free after all closed: %d\n", fr);
    CHECK(fr == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
    return 0;
}
