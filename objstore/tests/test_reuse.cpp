#include <cstring>

#include "common.hpp"

// Address reuse across raw and metadata space, decided only from the write trace.
//
// Setup shared by every run: accumulator, metadata/small-data aggregation and sieving are off
// (query flags and H5Pset_meta_block_size/small_data_block_size = 0); strategy is
// FSM_AGGR, persist=false, threshold=1. Only the free-list map differs between the test and the
// control.
//
// OBSERVATION (variants tried, all with H5FD_FLMAP_SINGLE):
//  A1 raw->meta with no flush after the chunk write, no strategy flush points: no reuse seen in the
//     exploratory run (chunks were written only at close, after the group header was placed).
//  A2 raw->meta with a flush after the chunk write, sentinel group, set_extent 128->64, new group,
//     flush: REPRODUCED. Chunk 2 (256 bytes) was freed and the new group's 147-byte object header
//     was written inside it.
//  B1 meta->raw, 64-int (256 byte) dataset, no flush after the first group: NOT reused. The freed
//     object header is 147 bytes, so a 256 byte block cannot fit; it went to EOA. (Two things
//     differed from B2, so this run does not say which one mattered; the flush is kept as a precaution.)
//  B2 meta->raw, 36-int (144 byte) dataset, flush after the first group: REPRODUCED. The raw
//     block landed at the freed object header address.
// Control (dichotomy map): same recipes, no cross-type overlap in either direction.

namespace {

const char *
mt_name(int t)
{
    static const char *n[] = {"DEFAULT", "SUPER", "BTREE", "DRAW", "GHEAP", "LHEAP", "OHDR"};
    return t >= 0 && t < 7 ? n[t] : "?";
}

struct overlap_t {
    bool     found = false;
    uint64_t addr = 0, size = 0, first_seq = 0, later_seq = 0, later_addr = 0, later_size = 0;
    int      first_type = -1, later_type = -1;
};

// First write of type `first_is_raw ? DRAW : metadata`, later write of the other class, overlapping.
overlap_t
find_overlap(const std::vector<rec_t> &t, bool first_is_raw)
{
    auto is_raw = [](const rec_t &r) { return r.mem_type == H5FD_MEM_DRAW; };
    for (size_t i = 0; i < t.size(); ++i) {
        if (std::string(t[i].callback) != "write" || t[i].status != 0 || is_raw(t[i]) != first_is_raw)
            continue;
        for (size_t j = i + 1; j < t.size(); ++j) {
            if (std::string(t[j].callback) != "write" || t[j].status != 0 || is_raw(t[j]) == first_is_raw)
                continue;
            const uint64_t lo = std::max(t[i].addr, t[j].addr);
            const uint64_t hi = std::min(t[i].addr + t[i].size, t[j].addr + t[j].size);
            if (lo < hi)
                return {true,      lo,        hi - lo,       t[i].seq,     t[j].seq,
                        t[j].addr, t[j].size, t[i].mem_type, t[j].mem_type};
        }
    }
    return {};
}

void
say(const char *tag, const overlap_t &o)
{
    if (!o.found) {
        std::fprintf(stderr, "OBSERVATION: %s: no overlap\n", tag);
        return;
    }
    std::fprintf(stderr,
                 "OBSERVATION: %s: overlap [%llu,+%llu) first write seq=%llu type=%s, later write seq=%llu "
                 "type=%s addr=%llu size=%llu\n",
                 tag, (unsigned long long)o.addr, (unsigned long long)o.size, (unsigned long long)o.first_seq,
                 mt_name(o.first_type), (unsigned long long)o.later_seq, mt_name(o.later_type),
                 (unsigned long long)o.later_addr, (unsigned long long)o.later_size);
}

struct env_t {
    std::string           path;
    objstore_probe_txn_t *txn  = objstore_probe_txn_create();
    hid_t                 fapl = H5Pcreate(H5P_FILE_ACCESS);
    hid_t                 fcpl = H5Pcreate(H5P_FILE_CREATE);
    explicit env_t(const char *stem, objstore_probe_flmap_t map) : path(tmp_path(stem))
    {
        objstore_probe_features_t ft{0, 0, 0, 0};
        CHECK(H5Pset_fapl_objstore_probe_ex(fapl, txn, map, &ft) >= 0);
        CHECK(H5Pset_meta_block_size(fapl, 0) >= 0);
        CHECK(H5Pset_small_data_block_size(fapl, 0) >= 0);
        CHECK(H5Pset_file_space_strategy(fcpl, H5F_FSPACE_STRATEGY_FSM_AGGR, 0, 1) >= 0);
    }
    ~env_t()
    {
        H5Pclose(fapl);
        H5Pclose(fcpl);
        CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
        ::unlink(path.c_str());
    }
    hid_t
    create()
    {
        return H5Fcreate(path.c_str(), H5F_ACC_TRUNC, fcpl, fapl);
    }
    // Read-only reopen through the probe without a transaction.
    hid_t
    reopen_ro(objstore_probe_flmap_t map)
    {
        hid_t ro = H5Pcreate(H5P_FILE_ACCESS);
        CHECK(H5Pset_fapl_objstore_probe_ex(ro, nullptr, map, nullptr) >= 0);
        hid_t f = H5Fopen(path.c_str(), H5F_ACC_RDONLY, ro);
        H5Pclose(ro);
        return f;
    }
};

bool
read_ints(hid_t f, const char *name, std::vector<int> &out)
{
    hid_t ds = H5Dopen2(f, name, H5P_DEFAULT);
    if (ds < 0)
        return false;
    hid_t    sp = H5Dget_space(ds);
    hssize_t n  = H5Sget_simple_extent_npoints(sp);
    out.assign(static_cast<size_t>(n), -1);
    bool ok = H5Dread(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, out.data()) >= 0;
    H5Sclose(sp);
    H5Dclose(ds);
    return ok;
}

bool
exists(hid_t f, const char *name)
{
    return H5Lexists(f, name, H5P_DEFAULT) > 0;
}

overlap_t
run_raw_to_meta(objstore_probe_flmap_t map, const char *stem)
{
    env_t e(stem, map);
    hid_t f = e.create();
    CHECK(f >= 0);
    objstore_probe_trace_clear();
    hsize_t dims[1] = {128}, mx[1] = {H5S_UNLIMITED}, ch[1] = {64};
    hid_t   dc = H5Pcreate(H5P_DATASET_CREATE);
    CHECK(H5Pset_chunk(dc, 1, ch) >= 0);
    hid_t sp = H5Screate_simple(1, dims, mx);
    hid_t ds = H5Dcreate2(f, "c", H5T_NATIVE_INT, sp, H5P_DEFAULT, dc, H5P_DEFAULT);
    CHECK(ds >= 0);
    int b[128];
    for (int i = 0; i < 128; ++i)
        b[i] = i;
    CHECK(H5Dwrite(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, b) >= 0);
    CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0); // chunk writes must reach the VFD before the free
    hid_t s = H5Gcreate2(f, "sentinel", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(s >= 0);
    hsize_t nd[1] = {64};
    CHECK(H5Dset_extent(ds, nd) >= 0);
    hid_t g = H5Gcreate2(f, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0);
    // An attribute written to the group whose header sits in the reused block.
    {
        hsize_t ad[1] = {1};
        hid_t   asp   = H5Screate_simple(1, ad, nullptr);
        hid_t   at    = H5Acreate2(g, "a", H5T_NATIVE_INT, asp, H5P_DEFAULT, H5P_DEFAULT);
        int     av    = 4711;
        CHECK(at >= 0 && H5Awrite(at, H5T_NATIVE_INT, &av) >= 0);
        H5Aclose(at);
        H5Sclose(asp);
    }
    CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
    H5Gclose(g);
    H5Gclose(s);
    H5Dclose(ds);
    H5Sclose(sp);
    H5Pclose(dc);
    CHECK(H5Fclose(f) >= 0);
    auto t = trace();
    for (const auto &r : t)
        if (std::string(r.callback) == "write" && r.mem_type == H5FD_MEM_DEFAULT)
            CHECK(!"accumulator is off, write must carry a specific type");

    hid_t ro = e.reopen_ro(map);
    CHECK(ro >= 0);
    std::vector<int> v;
    CHECK(read_ints(ro, "c", v) && v.size() == 64);
    for (int i = 0; i < 64; ++i)
        CHECK(v[i] == i);
    CHECK(exists(ro, "g") && exists(ro, "sentinel"));
    {
        // The object header, not just the link, survived the reuse.
        hid_t g = H5Gopen2(ro, "g", H5P_DEFAULT);
        CHECK(g >= 0);
        hid_t at = H5Aopen(g, "a", H5P_DEFAULT);
        CHECK(at >= 0);
        int av = 0;
        CHECK(H5Aread(at, H5T_NATIVE_INT, &av) >= 0 && av == 4711);
        H5Aclose(at);
        H5Gclose(g);
    }
    CHECK(H5Fclose(ro) >= 0);
    return find_overlap(t, true);
}

overlap_t
run_meta_to_raw(objstore_probe_flmap_t map, const char *stem)
{
    env_t e(stem, map);
    hid_t f = e.create();
    CHECK(f >= 0);
    objstore_probe_trace_clear();
    hid_t g1 = H5Gcreate2(f, "g1", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g1 >= 0);
    H5Gclose(g1);
    CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0); // the header must be on the VFD before it is freed
    hsize_t dims[1] = {36};                    // 144 bytes: fits the 147 byte group object header
    hid_t   dc      = H5Pcreate(H5P_DATASET_CREATE);
    CHECK(H5Pset_alloc_time(dc, H5D_ALLOC_TIME_LATE) >= 0);
    hid_t sp = H5Screate_simple(1, dims, nullptr);
    hid_t ds = H5Dcreate2(f, "d", H5T_NATIVE_INT, sp, H5P_DEFAULT, dc, H5P_DEFAULT);
    CHECK(ds >= 0);
    hid_t s = H5Gcreate2(f, "sentinel", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(s >= 0);
    CHECK(H5Ldelete(f, "g1", H5P_DEFAULT) >= 0);
    int b[36];
    for (int i = 0; i < 36; ++i)
        b[i] = 1000 + i;
    CHECK(H5Dwrite(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, b) >= 0);
    CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
    H5Gclose(s);
    H5Dclose(ds);
    H5Sclose(sp);
    H5Pclose(dc);
    CHECK(H5Fclose(f) >= 0);
    auto t = trace();
    for (const auto &r : t)
        if (std::string(r.callback) == "write" && r.mem_type == H5FD_MEM_DEFAULT)
            CHECK(!"accumulator is off, write must carry a specific type");

    hid_t ro = e.reopen_ro(map);
    CHECK(ro >= 0);
    std::vector<int> v;
    CHECK(read_ints(ro, "d", v) && v.size() == 36);
    for (int i = 0; i < 36; ++i)
        CHECK(v[i] == 1000 + i);
    CHECK(exists(ro, "sentinel") && !exists(ro, "g1"));
    {
        hid_t sg = H5Gopen2(ro, "sentinel", H5P_DEFAULT); // header placed next to the reused block
        CHECK(sg >= 0);
        H5Gclose(sg);
    }
    CHECK(H5Fclose(ro) >= 0);
    return find_overlap(t, false);
}

} // namespace

int
main(int argc, char **argv)
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    CHECK(argc == 2);
    const std::string which = argv[1];
    if (which == "raw_to_meta") {
        auto o = run_raw_to_meta(OBJSTORE_PROBE_FLMAP_SINGLE, "r2m_single");
        say("raw->meta SINGLE", o);
        CHECK(o.found && o.first_type == H5FD_MEM_DRAW && o.later_type != H5FD_MEM_DRAW);
        CHECK(o.first_seq < o.later_seq);
        auto c = run_raw_to_meta(OBJSTORE_PROBE_FLMAP_DICHOTOMY, "r2m_dich");
        say("raw->meta DICHOTOMY control", c);
        CHECK(!c.found);
    }
    else if (which == "meta_to_raw") {
        auto o = run_meta_to_raw(OBJSTORE_PROBE_FLMAP_SINGLE, "m2r_single");
        say("meta->raw SINGLE", o);
        CHECK(o.found && o.first_type != H5FD_MEM_DRAW && o.later_type == H5FD_MEM_DRAW);
        CHECK(o.first_seq < o.later_seq);
        auto c = run_meta_to_raw(OBJSTORE_PROBE_FLMAP_DICHOTOMY, "m2r_dich");
        say("meta->raw DICHOTOMY control", c);
        CHECK(!c.found);
    }
    else
        CHECK(!"unknown test");
    return 0;
}
