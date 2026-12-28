// objperf: paired reads (typically ROS3 versus objstore) or local native writes.
// See objstore/docs/objperf.md.
#include <hdf5.h>
#include <H5FDros3.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using clock_t_ = std::chrono::steady_clock;

struct source_t {
    std::string label, vfd, file, info;
};

struct options_t {
    source_t    src[2];
    std::string dataset;
    std::string region    = "us-east-2";
    unsigned    repeats   = 3;
    unsigned    blocks    = 1;
    hsize_t     rows      = 1; // dim-0 rows per block
    hsize_t     start     = 0; // first row of the first block
    hsize_t     stride    = 0; // rows between block starts; 0 = contiguous
    uint64_t    max_bytes = 64ull << 20;
};

struct sample_t {
    double open_s = 0, read_s = 0;
};

struct shape_t {
    std::vector<hsize_t> dims;
    size_t               elem = 0;
    H5T_class_t          cls  = H5T_NO_CLASS;
    bool
    equals(const shape_t &o) const
    {
        return dims == o.dims && elem == o.elem && cls == o.cls;
    }
};

double
seconds(clock_t_::time_point a, clock_t_::time_point b)
{
    return std::chrono::duration<double>(b - a).count();
}

void
fail_stack(const char *what, const std::string &who)
{
    std::fprintf(stderr, "ERROR %s: %s\n", who.c_str(), what);
    H5Eprint2(H5E_DEFAULT, stderr);
}

hid_t
make_fapl(const options_t &o, const source_t &s)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    if (fapl < 0)
        return -1;
    herr_t rc = -1;
    if (s.vfd == "sec2")
        rc = H5Pset_fapl_sec2(fapl);
    else if (s.vfd == "ros3") {
        H5FD_ros3_fapl_t fa{};
        fa.version      = H5FD_CURR_ROS3_FAPL_T_VERSION;
        fa.authenticate = false;
        std::snprintf(fa.aws_region, sizeof fa.aws_region, "%s", o.region.c_str());
        rc = H5Pset_fapl_ros3(fapl, &fa);
    }
    else if (s.vfd == "objstore")
        rc = H5Pset_driver_by_name(fapl, "objstore", s.info.c_str());
    if (rc < 0) {
        fail_stack("cannot set file driver", s.label);
        H5Pclose(fapl);
        return -1;
    }
    return fapl;
}

// Opens, reads every block into out, and times open and read separately.
// Returns false on any HDF5 error. Closing is outside both timers.
bool
run_source(const options_t &o, const source_t &s, std::vector<unsigned char> &out, shape_t &shape,
           sample_t &t)
{
    hid_t fapl = make_fapl(o, s), file = -1, dset = -1, space = -1, type = -1, mtype = -1;
    bool  ok = false;
    if (fapl < 0)
        return false;

    auto t0 = clock_t_::now();
    file    = H5Fopen(s.file.c_str(), H5F_ACC_RDONLY, fapl);
    if (file < 0) {
        fail_stack("H5Fopen failed", s.label);
        goto done;
    }
    dset = H5Dopen2(file, o.dataset.c_str(), H5P_DEFAULT);
    if (dset < 0) {
        fail_stack("H5Dopen2 failed", s.label);
        goto done;
    }
    space = H5Dget_space(dset);
    type  = H5Dget_type(dset);
    if (space < 0 || type < 0) {
        fail_stack("dataset metadata failed", s.label);
        goto done;
    }
    t.open_s = seconds(t0, clock_t_::now());

    {
        int rank = H5Sget_simple_extent_ndims(space);
        if (rank < 1) {
            std::fprintf(stderr, "ERROR %s: dataset is scalar or empty\n", s.label.c_str());
            goto done;
        }
        shape.dims.assign(rank, 0);
        H5Sget_simple_extent_dims(space, shape.dims.data(), nullptr);
        shape.cls = H5Tget_class(type);
        if (shape.cls != H5T_INTEGER && shape.cls != H5T_FLOAT) {
            std::fprintf(stderr, "ERROR %s: dataset is not an integer or float type\n", s.label.c_str());
            goto done;
        }
        mtype      = H5Tget_native_type(type, H5T_DIR_ASCEND);
        shape.elem = H5Tget_size(mtype);

        hsize_t row_elems = 1;
        for (int i = 1; i < rank; i++)
            row_elems *= shape.dims[i];
        hsize_t step = o.stride ? o.stride : o.rows;
        if (o.start + (hsize_t)(o.blocks - 1) * step + o.rows > shape.dims[0]) {
            std::fprintf(stderr, "ERROR %s: selection exceeds dim 0 extent %llu\n", s.label.c_str(),
                         (unsigned long long)shape.dims[0]);
            goto done;
        }
        uint64_t block_bytes = (uint64_t)o.rows * row_elems * shape.elem;
        if (block_bytes * o.blocks > o.max_bytes) {
            std::fprintf(stderr, "ERROR %s: selection of %llu bytes exceeds --max-bytes\n", s.label.c_str(),
                         (unsigned long long)(block_bytes * o.blocks));
            goto done;
        }
        out.assign(block_bytes * o.blocks, 0);

        std::vector<hsize_t> st(rank, 0), cnt(shape.dims);
        cnt[0]       = o.rows;
        hid_t mspace = H5Screate_simple(rank, cnt.data(), nullptr);
        if (mspace < 0) {
            fail_stack("H5Screate_simple failed", s.label);
            goto done;
        }
        double read_s = 0;
        for (unsigned b = 0; b < o.blocks; b++) {
            st[0] = o.start + b * step;
            if (H5Sselect_hyperslab(space, H5S_SELECT_SET, st.data(), nullptr, cnt.data(), nullptr) < 0) {
                fail_stack("H5Sselect_hyperslab failed", s.label);
                H5Sclose(mspace);
                goto done;
            }
            auto   r0 = clock_t_::now();
            herr_t rc = H5Dread(dset, mtype, mspace, space, H5P_DEFAULT, out.data() + b * block_bytes);
            read_s += seconds(r0, clock_t_::now());
            if (rc < 0) {
                fail_stack("H5Dread failed", s.label);
                H5Sclose(mspace);
                goto done;
            }
        }
        H5Sclose(mspace);
        t.read_s = read_s;
        ok       = true;
    }
done:
    if (mtype >= 0)
        H5Tclose(mtype);
    if (type >= 0)
        H5Tclose(type);
    if (space >= 0)
        H5Sclose(space);
    if (dset >= 0)
        H5Dclose(dset);
    if (file >= 0)
        H5Fclose(file);
    H5Pclose(fapl);
    return ok;
}

double
median(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : (v.size() % 2 ? v[v.size() / 2] : (v[v.size() / 2 - 1] + v[v.size() / 2]) / 2);
}

void
usage(const char *p)
{
    std::fprintf(
        stderr,
        "usage: %s --dataset=PATH --a-vfd=sec2|ros3|objstore --a-file=NAME [--a-info=STR] [--a-label=L]\n"
        "          --b-vfd=... --b-file=... [--b-info=STR] [--b-label=L]\n"
        "          [--rows=N] [--blocks=N] [--start=ROW] [--stride=ROWS] [--repeats=N]\n"
        "          [--max-bytes=N] [--region=R]\n"
        "or: objperf --mode=write --store=NEW_DIR [--elements=N] [--updates=N] [--update-elements=N]\n"
        "--a-info is the objstore driver string (commit=ID;opts). See objstore/docs/objperf.md.\n",
        p);
}

bool
take(const char *arg, const char *name, std::string &v)
{
    size_t n = std::strlen(name);
    if (std::strncmp(arg, name, n) != 0 || arg[n] != '=')
        return false;
    v = arg + n + 1;
    return true;
}

bool
parse_u64(const std::string &s, uint64_t &v)
{
    char *end            = nullptr;
    errno                = 0;
    unsigned long long x = std::strtoull(s.c_str(), &end, 10);
    if (s.empty() || *end || errno || s[0] == '-')
        return false;
    v = x;
    return true;
}

} // namespace

int run_write(int argc, char **argv);

int
main(int argc, char **argv)
{
    if (argc > 1 && !std::strcmp(argv[1], "--mode=write"))
        return run_write(argc, argv);
    options_t o;
    o.src[0].label = "a";
    o.src[1].label = "b";
    for (int i = 1; i < argc; i++) {
        std::string v;
        uint64_t    n    = 0;
        const char *a    = argv[i];
        bool        good = true;
        for (int k = 0; k < 2; k++) {
            std::string p = k ? "--b-" : "--a-";
            if (take(a, (p + "vfd").c_str(), o.src[k].vfd) || take(a, (p + "file").c_str(), o.src[k].file) ||
                take(a, (p + "info").c_str(), o.src[k].info) ||
                take(a, (p + "label").c_str(), o.src[k].label))
                goto next;
        }
        if (take(a, "--dataset", o.dataset) || take(a, "--region", o.region))
            goto next;
        if (take(a, "--rows", v) || take(a, "--blocks", v) || take(a, "--start", v) ||
            take(a, "--stride", v) || take(a, "--repeats", v) || take(a, "--max-bytes", v)) {
            good = parse_u64(v, n);
            if (!std::strncmp(a, "--rows", 6))
                o.rows = n;
            else if (!std::strncmp(a, "--blocks", 8))
                o.blocks = (unsigned)n;
            else if (!std::strncmp(a, "--start", 7))
                o.start = n;
            else if (!std::strncmp(a, "--stride", 8))
                o.stride = n;
            else if (!std::strncmp(a, "--repeats", 9))
                o.repeats = (unsigned)n;
            else
                o.max_bytes = n;
            if (good)
                goto next;
        }
        std::fprintf(stderr, "bad argument: %s\n", a);
        usage(argv[0]);
        return 2;
next:;
    }
    for (auto &s : o.src)
        if ((s.vfd != "sec2" && s.vfd != "ros3" && s.vfd != "objstore") || s.file.empty() ||
            (s.vfd == "objstore" && s.info.empty())) {
            usage(argv[0]);
            return 2;
        }
    if (o.dataset.empty() || !o.rows || !o.blocks || !o.repeats) {
        usage(argv[0]);
        return 2;
    }

    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    unsigned            errors = 0, mismatches = 0;
    std::vector<double> open_s[2], read_s[2];
    uint64_t            bytes = 0;
    std::printf("dataset=%s rows=%llu blocks=%u start=%llu stride=%llu repeats=%u\n", o.dataset.c_str(),
                (unsigned long long)o.rows, o.blocks, (unsigned long long)o.start,
                (unsigned long long)o.stride, o.repeats);

    for (unsigned r = 0; r < o.repeats; r++) {
        std::vector<unsigned char> buf[2];
        shape_t                    shape[2];
        sample_t                   t[2];
        bool                       ok[2] = {false, false};
        // Serial, alternating order so neither source always runs first.
        for (int j = 0; j < 2; j++) {
            int k = (j + r) % 2;
            ok[k] = run_source(o, o.src[k], buf[k], shape[k], t[k]);
            if (!ok[k])
                errors++;
        }
        for (int k = 0; k < 2; k++) {
            if (!ok[k]) {
                std::printf("repeat %u %s FAILED\n", r, o.src[k].label.c_str());
                continue;
            }
            bytes      = buf[k].size();
            double thr = t[k].read_s > 0 ? buf[k].size() / t[k].read_s / (1 << 20) : 0;
            std::printf("repeat %u %s open_ms=%.3f read_ms=%.3f bytes=%zu MiB/s=%.3f\n", r,
                        o.src[k].label.c_str(), t[k].open_s * 1e3, t[k].read_s * 1e3, buf[k].size(), thr);
            open_s[k].push_back(t[k].open_s);
            read_s[k].push_back(t[k].read_s);
        }
        if (ok[0] && ok[1]) {
            // Comparison is outside every timer.
            if (!shape[0].equals(shape[1]) || buf[0].size() != buf[1].size() ||
                std::memcmp(buf[0].data(), buf[1].data(), buf[0].size()) != 0) {
                mismatches++;
                size_t i = 0;
                size_t n = std::min(buf[0].size(), buf[1].size());
                while (i < n && buf[0][i] == buf[1][i])
                    i++;
                std::printf("repeat %u MISMATCH shape_equal=%d first_diff_byte=%zu\n", r,
                            (int)shape[0].equals(shape[1]), i);
            }
            else
                std::printf("repeat %u equal\n", r);
        }
    }

    for (int k = 0; k < 2; k++) {
        if (read_s[k].empty())
            continue;
        double mr = median(read_s[k]);
        std::printf("summary %s median_open_ms=%.3f median_read_ms=%.3f bytes=%llu median_MiB/s=%.3f\n",
                    o.src[k].label.c_str(), median(open_s[k]) * 1e3, mr * 1e3, (unsigned long long)bytes,
                    mr > 0 ? bytes / mr / (1 << 20) : 0);
    }
    std::printf("result errors=%u mismatches=%u %s\n", errors, mismatches,
                errors || mismatches ? "FAILED" : "ok");
    return errors || mismatches ? 1 : 0;
}
