#include <map>
#include <set>

#include "common.hpp"

static const char *
mt_name(int t)
{
    static const char *n[] = {"DEFAULT", "SUPER", "BTREE", "DRAW", "GHEAP", "LHEAP", "OHDR"};
    return t >= 0 && t < 7 ? n[t] : "?";
}

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    auto  path = tmp_path("mem_types");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);

    objstore_probe_trace_clear();
    hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    CHECK(f >= 0);
    hid_t g = H5Gcreate2(f, "grp", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0);
    hsize_t dims[2] = {64, 64}, chunk[2] = {16, 16};
    hid_t   dcpl = H5Pcreate(H5P_DATASET_CREATE);
    H5Pset_chunk(dcpl, 2, chunk);
    hid_t sp = H5Screate_simple(2, dims, nullptr);
    hid_t ds = H5Dcreate2(g, "chunked", H5T_NATIVE_DOUBLE, sp, H5P_DEFAULT, dcpl, H5P_DEFAULT);
    CHECK(ds >= 0);
    std::vector<double> buf(64 * 64, 1.5);
    CHECK(H5Dwrite(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf.data()) >= 0);
    hid_t asp = H5Screate(H5S_SCALAR);
    hid_t at  = H5Acreate2(g, "a", H5T_NATIVE_INT, asp, H5P_DEFAULT, H5P_DEFAULT);
    int   v   = 7;
    CHECK(H5Awrite(at, H5T_NATIVE_INT, &v) >= 0);
    // A variable-length string forces a global heap collection.
    hid_t st = H5Tcopy(H5T_C_S1);
    H5Tset_size(st, H5T_VARIABLE);
    hid_t       ssp = H5Screate(H5S_SCALAR);
    hid_t       sat = H5Acreate2(g, "vs", st, ssp, H5P_DEFAULT, H5P_DEFAULT);
    const char *s   = "hello";
    CHECK(H5Awrite(sat, st, &s) >= 0);
    // Many links in one group force a link-info/heap path.
    for (int i = 0; i < 40; ++i) {
        std::string n = "link_with_a_long_name_" + std::to_string(i);
        hid_t       x = H5Gcreate2(g, n.c_str(), H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        H5Gclose(x);
    }
    H5Aclose(sat);
    H5Sclose(ssp);
    H5Tclose(st);
    H5Aclose(at);
    H5Sclose(asp);
    H5Dclose(ds);
    H5Sclose(sp);
    H5Pclose(dcpl);
    H5Gclose(g);
    CHECK(H5Fclose(f) >= 0);

    auto                                 t = trace();
    std::map<std::string, std::set<int>> seen; // callback -> mem types
    std::map<int, int>                   w, rd;
    for (auto &r : t) {
        std::string cb = r.callback;
        if (r.mem_type >= 0)
            seen[cb].insert(r.mem_type);
        if (cb == "write")
            w[r.mem_type]++;
        if (cb == "read")
            rd[r.mem_type]++;
    }
    for (auto &[cb, s2] : seen) {
        std::fprintf(stderr, "%-10s types:", cb.c_str());
        for (int x : s2)
            std::fprintf(stderr, " %s", mt_name(x));
        std::fprintf(stderr, "\n");
    }
    for (auto &[k, n] : w)
        std::fprintf(stderr, "writes %s: %d\n", mt_name(k), n);
    for (auto &[k, n] : rd)
        std::fprintf(stderr, "reads  %s: %d\n", mt_name(k), n);

    // OBSERVATION, not a design choice: write() sees only DEFAULT (metadata, via the accumulator)
    // and DRAW; the finer types appear only in get_eoa/set_eoa/get_eof.
    CHECK(w[H5FD_MEM_DRAW] > 0 && w[H5FD_MEM_DEFAULT] > 0);
    CHECK(w[H5FD_MEM_SUPER] == 0 && w[H5FD_MEM_OHDR] == 0 && w[H5FD_MEM_BTREE] == 0);
    // Every write/read type is a valid H5FD_mem_t and every write carries a type.
    for (auto &r : t)
        if (std::string(r.callback) == "write" || std::string(r.callback) == "read")
            CHECK(r.mem_type >= 0 && r.mem_type < H5FD_MEM_NTYPES);
    // Observation: whether GHEAP/BTREE/LHEAP appear is recorded in the log above, not required.
    CHECK(seen["set_eoa"].size() >= 2);

    // Re-read everything to see read types.
    objstore_probe_trace_clear();
    f = H5Fopen(path.c_str(), H5F_ACC_RDONLY, fapl);
    CHECK(f >= 0);
    g  = H5Gopen2(f, "grp", H5P_DEFAULT);
    ds = H5Dopen2(g, "chunked", H5P_DEFAULT);
    CHECK(ds >= 0);
    CHECK(H5Dread(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf.data()) >= 0);
    for (double d : buf)
        CHECK(d == 1.5);
    H5Dclose(ds);
    H5Gclose(g);
    CHECK(H5Fclose(f) >= 0);
    t                = trace();
    int           nr = 0;
    std::set<int> rt;
    for (auto &r : t)
        if (std::string(r.callback) == "read") {
            ++nr;
            rt.insert(r.mem_type);
        }
    std::fprintf(stderr, "re-read: %d reads, types:", nr);
    for (int x : rt)
        std::fprintf(stderr, " %s", mt_name(x));
    std::fprintf(stderr, "\n");
    CHECK(nr > 0 && rt.count(H5FD_MEM_DRAW) == 1);

    H5Pclose(fapl);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
    return 0;
}
