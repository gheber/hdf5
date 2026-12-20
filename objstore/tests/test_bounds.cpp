#include <sys/stat.h>

#include <cstring>

#include "H5FDdevelop.h"
#include "common.hpp"

// EOF/EOA bounds of the driver, driven through the public VFD API so the driver sees exactly the
// arguments written here. Buffers are pre-filled with a non-zero pattern: a zero-fill that did
// not run leaves the pattern behind and the check fails.

static off_t
phys_size(const std::string &path)
{
    struct stat sb;
    CHECK(::stat(path.c_str(), &sb) == 0);
    return sb.st_size;
}

static void
vfd_level()
{
    auto  path = tmp_path("bounds");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);
    H5FD_t *vf = H5FDopen(path.c_str(), H5F_ACC_RDWR | H5F_ACC_CREAT | H5F_ACC_TRUNC, fapl, HADDR_MAX);
    CHECK(vf != nullptr);

    const haddr_t eoa = 4096;
    CHECK(H5FDset_eoa(vf, H5FD_MEM_DRAW, eoa) >= 0);
    CHECK(H5FDget_eoa(vf, H5FD_MEM_DRAW) == eoa);

    unsigned char data[100];
    std::memset(data, 0xAB, sizeof data);
    CHECK(H5FDwrite(vf, H5FD_MEM_DRAW, H5P_DEFAULT, 0, sizeof data, data) >= 0);
    CHECK(H5FDget_eof(vf, H5FD_MEM_DRAW) == 100); // logical EOF is the written high-water mark
    CHECK(H5FDget_eoa(vf, H5FD_MEM_DRAW) == eoa); // and EOA is larger
    CHECK(phys_size(path) == 100);

    // EOF lies in the middle of the request: [0,100) from the file, [100,200) zero.
    unsigned char buf[200];
    std::memset(buf, 0x55, sizeof buf);
    CHECK(H5FDread(vf, H5FD_MEM_DRAW, H5P_DEFAULT, 0, sizeof buf, buf) >= 0);
    for (int i = 0; i < 100; ++i)
        CHECK(buf[i] == 0xAB);
    for (int i = 100; i < 200; ++i)
        CHECK(buf[i] == 0);

    // Entirely in [EOF, EOA).
    std::memset(buf, 0x55, sizeof buf);
    CHECK(H5FDread(vf, H5FD_MEM_DRAW, H5P_DEFAULT, 1000, sizeof buf, buf) >= 0);
    for (unsigned char b : buf)
        CHECK(b == 0);

    // Physical file shorter than the logical EOF: shrink it behind the driver's back.
    void *h = nullptr;
    CHECK(H5FDget_vfd_handle(vf, fapl, &h) >= 0 && h);
    CHECK(::ftruncate(*static_cast<int *>(h), 50) == 0);
    CHECK(phys_size(path) == 50);
    CHECK(H5FDget_eof(vf, H5FD_MEM_DRAW) == 100); // driver still reports the logical EOF
    std::memset(buf, 0x55, sizeof buf);
    CHECK(H5FDread(vf, H5FD_MEM_DRAW, H5P_DEFAULT, 0, 100, buf) >= 0);
    for (int i = 0; i < 50; ++i)
        CHECK(buf[i] == 0xAB);
    for (int i = 50; i < 100; ++i)
        CHECK(buf[i] == 0);  // short pread, remainder zero-filled
    CHECK(buf[100] == 0x55); // nothing written beyond the request

    // Requests ending at EOA are fine, one byte more is not.
    std::memset(buf, 0x55, sizeof buf);
    CHECK(H5FDread(vf, H5FD_MEM_DRAW, H5P_DEFAULT, eoa - 100, 100, buf) >= 0);
    objstore_probe_trace_clear();
    herr_t rr = H5FDread(vf, H5FD_MEM_DRAW, H5P_DEFAULT, eoa - 99, 100, buf);
    herr_t wr = H5FDwrite(vf, H5FD_MEM_DRAW, H5P_DEFAULT, eoa - 99, 100, data);
    CHECK(rr < 0);
    CHECK(wr < 0);
    H5Eclear2(H5E_DEFAULT);
    {
        auto t  = trace();
        int  ir = find_cb(t, "read"), iw = find_cb(t, "write");
        std::fprintf(stderr,
                     "OBSERVATION: past-EOA read: H5FDread=%d driver read record %s; write: H5FDwrite=%d "
                     "driver write record %s\n",
                     (int)rr, ir >= 0 ? "present" : "absent (library rejected first)", (int)wr,
                     iw >= 0 ? "present" : "absent (library rejected first)");
        if (ir >= 0)
            CHECK(t[ir].status == -1);
        if (iw >= 0)
            CHECK(t[iw].status == -1);
    }
    CHECK(H5FDget_eof(vf, H5FD_MEM_DRAW) == 100); // a failed write moved nothing

    // Truncate makes the physical size equal to EOA.
    CHECK(H5FDtruncate(vf, H5P_DEFAULT, false) >= 0);
    CHECK(phys_size(path) == (off_t)eoa);
    CHECK(H5FDget_eof(vf, H5FD_MEM_DRAW) == eoa);

    CHECK(H5FDclose(vf) >= 0);
    CHECK(objstore_probe_txn_attachments(txn) == 0);
    H5Pclose(fapl);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
}

// An early-allocated dataset that is never written reads back as the fill value (zero); the
// reads must have been served by the driver's zero fill, i.e. past the logical EOF.
static void
hdf5_level()
{
    auto  path = tmp_path("bounds_h5");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);
    hid_t f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    CHECK(f >= 0);
    hsize_t dims[1] = {4096}; // 16 KiB
    hid_t   dcpl    = H5Pcreate(H5P_DATASET_CREATE);
    CHECK(H5Pset_alloc_time(dcpl, H5D_ALLOC_TIME_EARLY) >= 0);
    int fill = -1;
    CHECK(H5Pget_fill_value(dcpl, H5T_NATIVE_INT, &fill) >= 0);
    CHECK(fill == 0);
    hid_t sp = H5Screate_simple(1, dims, nullptr);
    hid_t ds = H5Dcreate2(f, "unwritten", H5T_NATIVE_INT, sp, H5P_DEFAULT, dcpl, H5P_DEFAULT);
    CHECK(ds >= 0);
    // No flush: a flush would write the metadata and raise EOF to EOA, hiding the zero fill.
    objstore_probe_trace_clear();
    std::vector<int> v(4096, 0x5a5a5a5a);
    CHECK(H5Dread(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data()) >= 0);
    for (int x : v)
        CHECK(x == fill);
    auto t          = trace();
    bool beyond_eof = false;
    for (const auto &r : t)
        if (std::string(r.callback) == "read" && r.status == 0 && r.mem_type == H5FD_MEM_DRAW &&
            r.addr + r.size > r.eof_before)
            beyond_eof = true;
    std::fprintf(stderr,
                 "OBSERVATION: unwritten early-alloc dataset read reached the driver beyond EOF: %d\n",
                 (int)beyond_eof);
    CHECK(beyond_eof); // otherwise this test does not exercise the zero fill

    H5Dclose(ds);
    H5Sclose(sp);
    H5Pclose(dcpl);
    CHECK(H5Fclose(f) >= 0);
    H5Pclose(fapl);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
}

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    vfd_level();
    hdf5_level();
    return 0;
}
