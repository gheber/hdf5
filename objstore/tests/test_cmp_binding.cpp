#include "common.hpp"

static hid_t
fapl_for(objstore_probe_txn_t *txn)
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
    if (H5Pset_fapl_objstore_probe(p, txn) < 0)
        return -1;
    return p;
}

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    auto path = tmp_path("cmp_binding");

    auto *t1 = objstore_probe_txn_create();
    auto *t2 = objstore_probe_txn_create();
    CHECK(objstore_probe_txn_serial(t1) != objstore_probe_txn_serial(t2));
    CHECK(objstore_probe_txn_serial(t1) != 0 && objstore_probe_txn_serial(t2) != 0);
    hid_t p1 = fapl_for(t1), p2 = fapl_for(t2);

    // Seed a file through t1 so a second open has something to read.
    CHECK(write_basic_file(path.c_str(), p1) == 0);
    CHECK(objstore_probe_txn_attachments(t1) == 0);

    // Two opens, different transactions, same name, overlapping lifetimes.
    objstore_probe_trace_clear();
    hid_t fa = H5Fopen(path.c_str(), H5F_ACC_RDONLY, p1);
    CHECK(fa >= 0);
    hid_t fb = H5Fopen(path.c_str(), H5F_ACC_RDONLY, p2);
    std::fprintf(stderr, "OBSERVATION: second H5Fopen of same name with another txn -> %lld\n",
                 (long long)fb);
    dump_trace();
    auto t    = trace();
    int  ncmp = count_cb(t, "cmp");
    std::fprintf(stderr, "OBSERVATION: HDF5 called cmp %d time(s) during the two opens\n", ncmp);
    CHECK(fb >= 0);
    int opens = count_cb(t, "open");
    std::fprintf(stderr,
                 "OBSERVATION: open callbacks=%d (2 means no state sharing between the H5Fopen calls)\n",
                 opens);
    CHECK(opens == 2);
    // Distinct instances and distinct serials.
    int i1 = find_cb(t, "open"), i2 = find_cb(t, "open", i1 + 1);
    CHECK(t[i1].instance_id != t[i2].instance_id);
    CHECK(t[i1].txn_serial == objstore_probe_txn_serial(t1));
    CHECK(t[i2].txn_serial == objstore_probe_txn_serial(t2));
    for (auto &r : t)
        if (std::string(r.callback) == "cmp")
            CHECK(r.status != 0); // never equal for two transactions
    if (ncmp)
        std::fprintf(stderr, "OBSERVATION: cmp was invoked; results are nonzero\n");
    CHECK(objstore_probe_txn_attachments(t1) == 1 && objstore_probe_txn_attachments(t2) == 1);
    H5Fclose(fb);
    H5Fclose(fa);

    // Same transaction, different name: rejected at open.
    auto  other = tmp_path("cmp_binding_other");
    hid_t f     = H5Fopen(path.c_str(), H5F_ACC_RDONLY, p1);
    CHECK(f >= 0); // binds t1 to `path`
    // The binding is held while attached; once closed it is still the name seen first.
    hid_t g = H5Fcreate(other.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, p1);
    CHECK(g < 0);
    CHECK(::access(other.c_str(), F_OK) != 0);
    int io = find_last_cb(trace(), "open");
    CHECK(trace()[io].status == -1);
    H5Eclear2(H5E_DEFAULT);
    H5Fclose(f);
    // Observation (design choice of this probe): the binding outlives the attachment.
    g = H5Fcreate(other.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, p1);
    CHECK(g < 0);
    H5Eclear2(H5E_DEFAULT);

    // Read-only open without a transaction gets a fresh serial each time.
    hid_t pn = fapl_for(nullptr);
    CHECK(pn >= 0);
    objstore_probe_trace_clear();
    hid_t r1 = H5Fopen(path.c_str(), H5F_ACC_RDONLY, pn);
    hid_t r2 = H5Fopen(path.c_str(), H5F_ACC_RDONLY, pn);
    CHECK(r1 >= 0 && r2 >= 0);
    t  = trace();
    i1 = find_cb(t, "open");
    i2 = find_cb(t, "open", i1 + 1);
    CHECK(t[i1].txn_serial != t[i2].txn_serial);
    CHECK(t[i1].txn_serial != objstore_probe_txn_serial(t1) &&
          t[i1].txn_serial != objstore_probe_txn_serial(t2));
    H5Fclose(r1);
    H5Fclose(r2);
    // A writable open without a transaction is rejected.
    CHECK(H5Fcreate(other.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, pn) < 0);
    H5Eclear2(H5E_DEFAULT);

    H5Pclose(pn);
    H5Pclose(p1);
    H5Pclose(p2);
    CHECK(objstore_probe_txn_free(t1) == OBJSTORE_PROBE_OK);
    CHECK(objstore_probe_txn_free(t2) == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
    return 0;
}
