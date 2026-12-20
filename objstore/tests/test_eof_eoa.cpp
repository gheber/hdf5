#include "common.hpp"

static void
make_fapl_default(objstore_probe_txn_t *txn, hid_t fapl)
{
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);
}

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);

    // ---- Session 1: EOA runs ahead of EOF before close ----
    {
        auto  path = tmp_path("eof_eoa_ahead");
        auto *txn  = objstore_probe_txn_create();
        hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
        make_fapl_default(txn, fapl);
        hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
        CHECK(f >= 0);
        // Early allocation reserves 4096 bytes without writing any (no fill value is set).
        hsize_t dims[1] = {1024};
        hid_t   dcpl    = H5Pcreate(H5P_DATASET_CREATE);
        H5Pset_alloc_time(dcpl, H5D_ALLOC_TIME_EARLY);
        hid_t sp = H5Screate_simple(1, dims, nullptr);
        hid_t ds = H5Dcreate2(f, "reserved", H5T_NATIVE_INT, sp, H5P_DEFAULT, dcpl, H5P_DEFAULT);
        CHECK(ds >= 0);
        objstore_probe_trace_clear();
        // Nothing has flushed the metadata cache, so EOA is ahead of EOF here. A get_eof call is
        // forced through H5Fget_filesize, which asks the VFD for the logical EOF.
        hsize_t sz = 0;
        CHECK(H5Fget_filesize(f, &sz) >= 0);
        auto t  = trace();
        int  ig = find_last_cb(t, "get_eof");
        CHECK(ig >= 0);
        const rec_t &ge = t[ig];
        std::fprintf(stderr,
                     "OBSERVATION: before close: H5Fget_filesize=%llu get_eof returned=%lld eoa=%lld\n",
                     (unsigned long long)sz, (long long)ge.addr, (long long)ge.eoa_before);
        CHECK(ge.eoa_before > ge.addr);              // EOA exceeds EOF
        CHECK(ge.addr == ge.eof_before);             // get_eof returned the logical EOF
        CHECK(ge.addr != ge.eoa_before);             // and not EOA
        CHECK(sz == ge.eoa_before || sz == ge.addr); // whichever HDF5 reports is one of the two
        std::fprintf(stderr, "OBSERVATION: H5Fget_filesize reports %s\n",
                     sz == ge.eoa_before ? "EOA" : "EOF");

        H5Dclose(ds);
        H5Sclose(sp);
        H5Pclose(dcpl);
        CHECK(H5Fclose(f) >= 0);
        t      = trace();
        int lt = find_last_cb(t, "truncate");
        CHECK(lt >= 0);
        std::fprintf(stderr, "OBSERVATION: last truncate: eoa=%lld eof_before=%lld eof_after=%lld\n",
                     (long long)t[lt].eoa_before, (long long)t[lt].eof_before, (long long)t[lt].eof_after);
        CHECK(t[lt].eoa_before == t[lt].eoa_after);
        CHECK(t[lt].eof_after == t[lt].eoa_before); // final EOF equals final EOA
        // OBSERVATION: H5Fclose calls truncate twice; the first one raises EOF from the written
        // high-water mark to EOA, the last one finds them already equal.
        int ft = find_cb(t, "truncate");
        CHECK(ft >= 0 && ft != lt);
        CHECK(t[ft].eof_before < t[ft].eof_after && t[ft].eof_after == t[ft].eoa_before);
        H5Pclose(fapl);
        CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
        ::unlink(path.c_str());
    }

    // ---- Session 2: a trailing dataset is deleted, close-time truncate lowers EOF ----
    {
        auto  path = tmp_path("eof_eoa_shrink");
        auto *txn  = objstore_probe_txn_create();
        hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
        make_fapl_default(txn, fapl);
        hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
        CHECK(f >= 0);
        hsize_t dims[1] = {16384}; // 64 KiB
        hid_t   sp      = H5Screate_simple(1, dims, nullptr);
        hid_t   ds      = H5Dcreate2(f, "big", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        CHECK(ds >= 0);
        std::vector<int> buf(16384, 5);
        CHECK(H5Dwrite(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf.data()) >= 0);
        H5Dclose(ds);
        H5Sclose(sp);
        CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
        objstore_probe_trace_clear();
        CHECK(H5Ldelete(f, "big", H5P_DEFAULT) >= 0);
        hsize_t fsz = 0;
        CHECK(H5Fget_filesize(f, &fsz) >= 0); // forces a get_eof call while EOF is the old high-water mark
        CHECK(H5Fclose(f) >= 0);
        auto t  = trace();
        int  lt = find_last_cb(t, "truncate");
        CHECK(lt >= 0);
        const rec_t &tr = t[lt];
        std::fprintf(
            stderr, "OBSERVATION: shrink: last truncate eoa=%lld eof_before=%lld eof_after=%lld closing=%d\n",
            (long long)tr.eoa_before, (long long)tr.eof_before, (long long)tr.eof_after, tr.closing);
        CHECK(tr.closing == 1);
        CHECK(tr.eof_after == tr.eoa_before); // final EOF equals final EOA
        // OBSERVATION: the first close-time truncate does the shrinking (EOF was the old high-water
        // mark, EOA had already been lowered by set_eoa when the trailing block was freed); the
        // last truncate finds EOF == EOA.
        const rec_t &first = t[find_cb(t, "truncate")];
        std::fprintf(stderr, "OBSERVATION: shrink: first truncate eoa=%lld eof_before=%lld eof_after=%lld\n",
                     (long long)first.eoa_before, (long long)first.eof_before, (long long)first.eof_after);
        CHECK(first.closing == 1 && first.eof_before > first.eoa_before && first.eof_before >= 65536);
        CHECK(first.eof_after == first.eoa_before && first.eoa_before == tr.eoa_before);
        // Every get_eof record in this session returned the logical EOF, never EOA.
        int n_get = 0;
        for (const auto &r : t)
            if (std::string(r.callback) == "get_eof") {
                ++n_get;
                CHECK(r.addr == r.eof_before);
            }
        std::fprintf(
            stderr, "OBSERVATION: %d get_eof calls in the shrink session, all returned logical EOF\n", n_get);
        CHECK(n_get > 0);
        H5Pclose(fapl);
        CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
        ::unlink(path.c_str());
    }
    return 0;
}
