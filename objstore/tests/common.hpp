#pragma once

// Shared helpers for the probe tests. Tests print what they observe; the
// ctest log is the record.

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "objstore_probe.h"

using rec_t = objstore_probe_trace_record_t;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                    \
            dump_trace();                                                                                    \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

inline std::vector<rec_t>
trace()
{
    std::vector<rec_t> v;
    rec_t              r;
    for (size_t i = 0; objstore_probe_trace_get(i, &r) == 0; ++i)
        v.push_back(r);
    return v;
}

inline void
dump_trace()
{
    for (const auto &r : trace())
        std::fprintf(stderr,
                     "  #%llu %-16s inst=%llu txn=%lld mt=%d addr=%lld size=%lld cl=%d eoa=%lld>%lld "
                     "eof=%lld>%lld st=%d aux=%lld\n",
                     (unsigned long long)r.seq, r.callback, (unsigned long long)r.instance_id,
                     r.txn_serial == OBJSTORE_PROBE_NA ? -1LL : (long long)r.txn_serial, r.mem_type,
                     r.addr == OBJSTORE_PROBE_NA ? -1LL : (long long)r.addr,
                     r.size == OBJSTORE_PROBE_NA ? -1LL : (long long)r.size, r.closing,
                     r.eoa_before == OBJSTORE_PROBE_NA ? -1LL : (long long)r.eoa_before,
                     r.eoa_after == OBJSTORE_PROBE_NA ? -1LL : (long long)r.eoa_after,
                     r.eof_before == OBJSTORE_PROBE_NA ? -1LL : (long long)r.eof_before,
                     r.eof_after == OBJSTORE_PROBE_NA ? -1LL : (long long)r.eof_after, r.status,
                     r.aux == OBJSTORE_PROBE_NA ? -1LL : (long long)r.aux);
}

inline int
count_cb(const std::vector<rec_t> &t, const char *cb)
{
    int n = 0;
    for (const auto &r : t)
        if (std::string(r.callback) == cb)
            ++n;
    return n;
}

// Index of the first record named cb at or after `from`, or -1.
inline int
find_cb(const std::vector<rec_t> &t, const char *cb, size_t from = 0)
{
    for (size_t i = from; i < t.size(); ++i)
        if (std::string(t[i].callback) == cb)
            return static_cast<int>(i);
    return -1;
}

inline int
find_last_cb(const std::vector<rec_t> &t, const char *cb)
{
    for (size_t i = t.size(); i-- > 0;)
        if (std::string(t[i].callback) == cb)
            return static_cast<int>(i);
    return -1;
}

inline std::string
tmp_path(const char *stem)
{
    return std::string("objstore_probe_") + stem + "_" + std::to_string(::getpid()) + ".h5";
}

// Writes a small file: contiguous int dataset, an attribute, a group.
inline herr_t
write_basic_file(const char *path, hid_t fapl)
{
    hid_t f = H5Fcreate(path, H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    if (f < 0)
        return -1;
    hsize_t dims[1] = {16};
    hid_t   sp      = H5Screate_simple(1, dims, nullptr);
    hid_t   ds      = H5Dcreate2(f, "ds", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    int     buf[16];
    for (int i = 0; i < 16; ++i)
        buf[i] = i * 3 + 1;
    herr_t  rc       = H5Dwrite(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf);
    hsize_t adims[1] = {1};
    hid_t   asp      = H5Screate_simple(1, adims, nullptr);
    hid_t   at       = H5Acreate2(ds, "attr", H5T_NATIVE_INT, asp, H5P_DEFAULT, H5P_DEFAULT);
    int     av       = 42;
    rc |= H5Awrite(at, H5T_NATIVE_INT, &av);
    H5Aclose(at);
    H5Sclose(asp);
    H5Dclose(ds);
    H5Sclose(sp);
    rc |= H5Fclose(f);
    return rc < 0 ? -1 : 0;
}

inline bool
verify_basic_file(const char *path, hid_t fapl)
{
    hid_t f = H5Fopen(path, H5F_ACC_RDONLY, fapl);
    if (f < 0)
        return false;
    hid_t ds      = H5Dopen2(f, "ds", H5P_DEFAULT);
    int   buf[16] = {};
    bool  ok      = ds >= 0 && H5Dread(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf) >= 0;
    for (int i = 0; ok && i < 16; ++i)
        ok = buf[i] == i * 3 + 1;
    hid_t at = ok ? H5Aopen(ds, "attr", H5P_DEFAULT) : -1;
    int   av = 0;
    ok       = ok && at >= 0 && H5Aread(at, H5T_NATIVE_INT, &av) >= 0 && av == 42;
    if (at >= 0)
        H5Aclose(at);
    if (ds >= 0)
        H5Dclose(ds);
    ok = H5Fclose(f) >= 0 && ok;
    return ok;
}
