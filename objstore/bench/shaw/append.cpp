// Local workloads from objstore/docs/versioned-qualification.md: repeated append and reopen (resize.py), real
// local store, scoped adaptive 4 KiB map policy selected from genesis. Standalone: not part of any CMake
// target.
//
//   append [--out=DIR] [--case=append|resize|both|recent10|recent1000|sparse30|full|regrow|reuse]
//   [--steps=99] [--keep]
//
// Genesis is the empty HDF5 image published as native pages with map_policy_t::scoped_adaptive (the same
// recipe as objperf_write.cpp s3_genesis), because a scoped writer refuses an external base. Every later
// commit goes through the shipped C API with OS_MAP_SCOPED_ADAPTIVE. The representation of each commit is
// read back from the commit object. Output: report-<case>.jsonl and summary-<case>.txt in DIR.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore/publication_journal.hpp"
#include "objstore/store_io.hpp"
#include "objstore_vfd.h"

namespace fs = std::filesystem;
using clk    = std::chrono::steady_clock;

namespace {

[[noreturn]] void
fail(const std::string &what)
{
    throw std::runtime_error(what);
}
void
check(bool ok, const char *what)
{
    if (!ok)
        fail(what);
}
double
secs(clk::time_point a, clk::time_point b)
{
    return std::chrono::duration<double>(b - a).count();
}

struct h_t {
    hid_t id;
    herr_t (*rel)(hid_t);
    h_t(hid_t i, herr_t (*r)(hid_t)) : id(i), rel(r)
    {
        check(id >= 0, "HDF5 open/create");
    }
    h_t(const h_t &) = delete;
    ~h_t()
    {
        if (id >= 0)
            rel(id);
    }
    void
    close()
    {
        check(rel(id) >= 0, "HDF5 close");
        id = -1;
    }
};

struct store_t {
    os_store_t *p = nullptr;
    ~store_t()
    {
        if (p)
            os_store_free(&p);
    }
};

struct txn_t {
    os_txn_t *p = nullptr;
    ~txn_t()
    {
        if (p) {
            os_decide(p, 0);
            os_release(p);
            os_abort(p);
            os_free(&p);
        }
    }
    hid_t
    open(os_store_t *s, bool write, const char *selector, int policy, size_t cache_pages)
    {
        if (write)
            check(os_begin_with_map(s, OS_UPDATE, selector, nullptr, "shaw.h5", 1, policy, &p) == OS_OK,
                  "os_begin update");
        else if (cache_pages)
            check(os_begin_read_cached(s, OS_COMMIT, selector, "shaw.h5", 1, cache_pages, &p) == OS_OK && p,
                  "os_begin_read_cached");
        else
            check(os_begin_with_map(s, OS_COMMIT, selector, nullptr, "shaw.h5", 1, policy, &p) == OS_OK && p,
                  "os_begin commit");
        h_t   f(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
        hid_t file;
        check(H5Pset_fapl_objstore(f.id, p) >= 0 && os_open(p, f.id, &file) == OS_OK, "os_open");
        return file;
    }
    void
    finish_reader()
    {
        check(os_close(p) == OS_OK && os_abort(p) == OS_OK && os_free(&p) == OS_OK, "close reader");
    }
};

struct dir_sizes_t {
    int64_t packs = 0, nodes = 0, commits = 0, other = 0;
    int64_t npacks = 0, nnodes = 0, ncommits = 0;
    int64_t
    total() const
    {
        return packs + nodes + commits + other;
    }
};

dir_sizes_t
sizes(const fs::path &store)
{
    dir_sizes_t     s;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(store, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const int64_t n = int64_t(it->file_size(ec));
        const auto    r = fs::relative(it->path(), store).begin()->string();
        if (r == "packs")
            s.packs += n, ++s.npacks;
        else if (r == "nodes")
            s.nodes += n, ++s.nnodes;
        else if (r == "commits")
            s.commits += n, ++s.ncommits;
        else
            s.other += n;
    }
    return s;
}

struct case_t {
    std::string                                 name;
    std::vector<hsize_t>                        chunk, initial_dims;
    double                                      fill = 0;
    std::vector<std::string>                    names{"data"};
    hid_t                                       dtype = H5T_IEEE_F64LE;
    std::function<void(int, size_t, hid_t)>     assign;
    std::vector<std::vector<double>>            models;
    std::vector<size_t>                         touched;
    bool                                        history = false;
    std::vector<std::string>                    branches, stages;
    int                                         steps;
    std::function<std::vector<hsize_t>(int)>    dims;    // shape at version v
    std::function<double(int, const hsize_t *)> value;   // expected element at version v
    std::function<void(int, hid_t, hid_t)>      edit;    // (v, dataset, file) after set_extent
    std::function<uint64_t(int)>                changed; // payload bytes assigned at version v
    std::vector<std::pair<std::vector<hsize_t>, std::vector<hsize_t>>> slices; // start, count crossing chunks
};

// Build all edits and independent, flat per-version snapshots before timing.
case_t
recent(int k, int steps)
{
    case_t c;
    c.name    = "recent" + std::to_string(k);
    c.names   = {"x", "y", "value"};
    c.chunk   = {1000};
    c.steps   = steps;
    c.history = k == 10;
    c.dims    = [](int) { return std::vector<hsize_t>{5000}; };
    c.changed = [k](int v) { return 3 * (v ? k : 5000) * sizeof(double); };
    std::mt19937_64                        rng(17);
    std::uniform_real_distribution<double> draw;
    std::vector<double>                    weights;
    for (int r = 0; r < 5000; ++r)
        weights.push_back(1.0 / (1 + r));
    std::discrete_distribution<int>   rank(weights.begin(), weights.end());
    std::vector<std::vector<hsize_t>> pos(steps + 1);
    std::vector<std::vector<double>>  vals(steps + 1);
    std::vector<double>               model(15000);
    for (int v = 0; v <= steps; ++v) {
        std::set<hsize_t> rows, chunks;
        if (v) {
            // Reject repeats to sample without replacement, then write in increasing order.
            while (int(rows.size()) < k)
                rows.insert(4999 - rank(rng));
            pos[v].assign(rows.begin(), rows.end());
            for (auto row : rows)
                chunks.insert(row / 1000);
        }
        c.touched.push_back(v ? chunks.size() : 5);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < (v ? k : 5000); ++j) {
                double x = draw(rng);
                vals[v].push_back(x);
                model[i * 5000 + (v ? pos[v][j] : j)] = x;
            }
        c.models.push_back(model);
    }
    c.assign = [pos = std::move(pos), vals = std::move(vals)](int v, size_t i, hid_t ds) {
        const hsize_t n = v ? pos[v].size() : 5000;
        h_t           space(H5Dget_space(ds), H5Sclose);
        h_t           mem(H5Screate_simple(1, &n, nullptr), H5Sclose);
        if (v)
            check(H5Sselect_elements(space.id, H5S_SELECT_SET, n, pos[v].data()) >= 0, "select rows");
        check(H5Dwrite(ds, H5T_NATIVE_DOUBLE, mem.id, space.id, H5P_DEFAULT, vals[v].data() + i * n) >= 0,
              "write observations");
    };
    return c;
}

case_t
columns(bool sparse, int steps, bool reuse = false)
{
    case_t c;
    c.name  = sparse ? "sparse30" : "full";
    c.chunk = {600, 2, 4};
    if (reuse) {
        c.name     = "reuse";
        c.chunk    = {300, 100, 2};
        c.branches = {"main", "main", "main", "main", "x", "y"};
        c.stages   = {"A", "B", "unchanged", "restoreA", "editX", "editY"};
        check(steps == 5 && sparse, "invalid reuse trace");
    }
    c.dtype                                           = H5T_IEEE_F32LE;
    c.steps                                           = steps;
    c.dims                                            = [](int) { return std::vector<hsize_t>{2, 15220, 2}; };
    const size_t                          full_chunks = (15220 + c.chunk[1] - 1) / c.chunk[1];
    std::mt19937_64                       rng(17);
    std::uniform_real_distribution<float> draw;
    std::uniform_int_distribution<int>    column(0, 15219);
    std::vector<std::vector<hsize_t>>     cols(steps + 1);
    std::vector<std::vector<float>>       vals(steps + 1);
    std::vector<double>                   model(60880);
    for (int v = 0; v <= steps; ++v) {
        if (reuse && v >= 3)
            model = c.models.front(); // Each branch starts at A, not the preceding edit.
        if (reuse && (v == 2 || v == 3)) {
            if (v == 3)
                vals[v] = vals.front();
            c.touched.push_back(v == 2 ? 0 : full_chunks);
            c.models.push_back(model);
            continue;
        }
        if (v && sparse) {
            std::set<hsize_t> selected, chunks;
            while (selected.size() < 30)
                selected.insert(column(rng));
            cols[v].assign(selected.begin(), selected.end());
            for (auto y : selected)
                chunks.insert(y / c.chunk[1]);
            c.touched.push_back(chunks.size());
        }
        else
            c.touched.push_back(full_chunks);
        const size_t n = cols[v].empty() ? 15220 : cols[v].size();
        for (size_t x = 0; x < 2; ++x)
            for (size_t j = 0; j < n; ++j)
                for (size_t z = 0; z < 2; ++z) {
                    const auto y = cols[v].empty() ? j : cols[v][j];
                    float      f = draw(rng);
                    vals[v].push_back(f);
                    model[(x * 15220 + y) * 2 + z] = f;
                }
        c.models.push_back(model);
    }
    if (reuse)
        check(c.models[4] != c.models[5], "identical branch edits");
    std::vector<size_t> bytes;
    for (const auto &a : vals)
        bytes.push_back(a.size() * sizeof(float));
    c.changed = [bytes](int v) { return bytes.at(v); };
    c.assign  = [cols = std::move(cols), vals = std::move(vals)](int v, size_t, hid_t ds) {
        const auto &a = vals[v];
        if (a.empty())
            return; // Unchanged B: no dataset writes.
        if (cols[v].empty()) {
            check(H5Dwrite(ds, H5T_NATIVE_FLOAT, H5S_ALL, H5S_ALL, H5P_DEFAULT, a.data()) >= 0, "write full");
            return;
        }
        const hsize_t count[] = {2, 1, 2};
        h_t           space(H5Dget_space(ds), H5Sclose);
        h_t           mem(H5Screate_simple(3, count, nullptr), H5Sclose);
        const size_t  n = cols[v].size();
        for (size_t j = 0; j < n; ++j) {
            const hsize_t start[] = {0, cols[v][j], 0};
            const float   col[]   = {a[2 * j], a[2 * j + 1], a[2 * (n + j)], a[2 * (n + j) + 1]};
            check(H5Sselect_hyperslab(space.id, H5S_SELECT_SET, start, nullptr, count, nullptr) >= 0 &&
                       H5Dwrite(ds, H5T_NATIVE_FLOAT, mem.id, space.id, H5P_DEFAULT, col) >= 0,
                   "write column");
        }
    };
    return c;
}

case_t
regrow(int fill)
{
    case_t c;
    c.name   = fill ? "regrow" : "regrow0";
    c.dtype  = H5T_STD_I32LE;
    c.fill   = fill;
    c.chunk  = {300, 100, 2};
    c.steps  = 3;
    c.stages = {"initial", "grow", "shrink", "regrow"};
    c.dims   = [](int v) {
        if (!v)
            return std::vector<hsize_t>{2, 15220, 2};
        return v == 2 ? std::vector<hsize_t>{1, 15000, 2} : std::vector<hsize_t>{3, 15222, 2};
    };
    c.value = [fill](int v, const hsize_t *ix) -> double {
        const bool survivor = v < 2 ? ix[0] < 2 && ix[1] < 15220 : ix[0] == 0 && ix[1] < 15000;
        if (!survivor)
            return fill;
        return 1 + (ix[0] * 15220 + ix[1]) * 2 + ix[2];
    };
    c.changed = [](int v) { return v ? 0 : 2 * 15220 * 2 * sizeof(int32_t); };
    c.edit    = [](int, hid_t, hid_t) {};
    c.slices  = {{{0, 14995, 0}, {2, 10, 2}}, {{0, 15215, 0}, {3, 7, 2}}};
    return c;
}

std::vector<double>
expected_array(const case_t &c, int v)
{
    const auto          d = c.dims(v);
    std::vector<double> a(d[0] * d[1] * d[2]);
    size_t              i = 0;
    for (hsize_t x = 0; x < d[0]; ++x)
        for (hsize_t y = 0; y < d[1]; ++y)
            for (hsize_t z = 0; z < d[2]; ++z) {
                const hsize_t ix[3] = {x, y, z};
                a[i++]              = c.value(v, ix);
            }
    return a;
}

struct row_t {
    int         version;
    std::string commit, parent;
    bool        scoped, dense_root;
    unsigned    height, page_log2;
    uint64_t    eof, eoa, changed_bytes;
    double      open, write, close, decide, publish, free_;
    dir_sizes_t before, after;
};

std::string
hex(const objstore::sha256_t &d)
{
    return objstore::format_hex64(d);
}

objstore::commit_t
commit_info(objstore::object_store_t &s, const std::string &id)
{
    auto c = objstore::read_commit(s, id);
    check(bool(c), "read_commit");
    return *c;
}

// Historical probes run in fresh transactions, before the full read warms the dataset.
double
read_model(os_store_t *store, const case_t &c, int v, const std::string &commit, int mode, std::ostream &jl,
           const char *label = nullptr, std::mt19937_64 *rng = nullptr)
{
    txn_t        tx;
    hid_t        file   = tx.open(store, false, commit.c_str(), OS_MAP_SCOPED_ADAPTIVE, mode ? 0 : 256);
    const auto   shape  = c.dims(v);
    const int    rank   = int(shape.size());
    const auto   append = c.assign ? std::vector<double>{} : expected_array(c, v);
    const auto  &model  = c.assign ? c.models.at(v) : append;
    const size_t n      = model.size() / c.names.size();
    double       total  = 0;
    for (size_t i = 0; i < c.names.size(); ++i) {
        h_t                  ds(H5Dopen2(file, c.names[i].c_str(), H5P_DEFAULT), H5Dclose);
        h_t                  sp(H5Dget_space(ds.id), H5Sclose);
        h_t                  ty(H5Dget_type(ds.id), H5Tclose);
        h_t                  pl(H5Dget_create_plist(ds.id), H5Pclose);
        std::vector<hsize_t> dims(rank), maxdims(rank), chunks(rank);
        double               fill;
        check(H5Sget_simple_extent_ndims(sp.id) == rank &&
                  H5Sget_simple_extent_dims(sp.id, dims.data(), maxdims.data()) == rank && dims == shape &&
                  maxdims == std::vector<hsize_t>(rank, H5S_UNLIMITED) && H5Tequal(ty.id, c.dtype) > 0 &&
                  H5Pget_chunk(pl.id, rank, chunks.data()) == rank && chunks == c.chunk &&
                  H5Pget_fill_value(pl.id, H5T_NATIVE_DOUBLE, &fill) >= 0 && fill == c.fill &&
                  H5Sget_simple_extent_npoints(sp.id) == hssize_t(n),
              "dataset metadata mismatch");
        const auto want = model.begin() + i * n;
        auto       read = [&](hid_t mem, hid_t space, size_t count, size_t offset) {
            std::vector<double> got(count);
            auto                start = clk::now();
            auto                rc = H5Dread(ds.id, H5T_NATIVE_DOUBLE, mem, space, H5P_DEFAULT, got.data());
            auto                elapsed = secs(start, clk::now());
            check(rc >= 0 && std::equal(got.begin(), got.end(), want + offset), "snapshot data mismatch");
            return elapsed;
        };
        double point = 0, slice = 0;
        if (label) {
            // Append and corrections have one leading row or rank one: both slices are contiguous.
            const size_t         index = std::uniform_int_distribution<size_t>(0, n - 1)(*rng);
            std::vector<hsize_t> start(rank), count(rank, 1);
            size_t               rem = index;
            for (int j = rank - 1; j >= 0; --j) {
                start[j] = rem % dims[j];
                rem /= dims[j];
            }
            auto slab = [&](hsize_t length, size_t offset) {
                h_t mem(H5Screate_simple(1, &length, nullptr), H5Sclose);
                check(H5Sselect_hyperslab(sp.id, H5S_SELECT_SET, start.data(), nullptr, count.data(),
                                          nullptr) >= 0,
                      "select probe");
                return read(mem.id, sp.id, length, offset);
            };
            point = slab(1, index);
            if (rank == 1) {
                start = {998};
                count = {4};
                slice = slab(4, 998);
            }
            else {
                start = {0, 0, 0};
                count = {1, 4, 2};
                slice = slab(8, 0);
            }
        }
        const double full = read(H5S_ALL, H5S_ALL, n, 0);
        total += full;
        if (label)
            jl << "{\"type\":\"history\",\"which\":\"" << label << "\",\"version\":" << v << ",\"commit\":\""
               << commit << "\",\"dataset\":\"" << c.names[i] << "\",\"value_s\":" << point
               << ",\"slice_s\":" << slice << ",\"full_s\":" << full << ",\"ok\":true}\n";
    }
    tx.finish_reader();
    return total;
}

// Reopen one exact commit and compare shape, dtype, layout, fill, full content and two probes.
// Returns an empty string on success, otherwise the first mismatch.
std::string
verify_one(os_store_t *store, const case_t &c, int v, const std::string &commit, int mode, double &read_s,
           std::string *evidence)
{
    txn_t       tx;
    hid_t       file = tx.open(store, false, commit.c_str(), OS_MAP_SCOPED_ADAPTIVE, mode == 0 ? 256 : 0);
    std::string err;
    {
        h_t        d(H5Dopen2(file, "/data", H5P_DEFAULT), H5Dclose);
        h_t        sp(H5Dget_space(d.id), H5Sclose);
        h_t        ty(H5Dget_type(d.id), H5Tclose);
        h_t        pl(H5Dget_create_plist(d.id), H5Pclose);
        const auto exp = c.dims(v);
        hsize_t    dims[3], maxd[3], ch[3];
        if (H5Sget_simple_extent_ndims(sp.id) != 3)
            err = "ndims != 3";
        else {
            H5Sget_simple_extent_dims(sp.id, dims, maxd);
            for (int i = 0; i < 3 && err.empty(); ++i)
                if (dims[i] != exp[i])
                    err = "shape mismatch dim " + std::to_string(i) + ": " + std::to_string(dims[i]) +
                          " != " + std::to_string(exp[i]);
        }
        if (err.empty() && !(H5Tequal(ty.id, c.dtype) > 0))
            err = "dtype mismatch";
        if (err.empty()) {
            for (int i = 0; i < 3; ++i)
                if (maxd[i] != H5S_UNLIMITED)
                    err = "maxdims not unlimited";
            if (H5Pget_layout(pl.id) != H5D_CHUNKED || H5Pget_chunk(pl.id, 3, ch) != 3)
                err = "not chunked";
            else
                for (int i = 0; i < 3; ++i)
                    if (ch[i] != c.chunk[i])
                        err = "chunk mismatch";
            double fv = 12345;
            H5Pget_fill_value(pl.id, H5T_NATIVE_DOUBLE, &fv);
            if (fv != c.fill)
                err = "fill value mismatch";
            if (evidence)
                *evidence = std::string(c.dtype == H5T_STD_I32LE ? "dtype=STD_I32LE" : "dtype=IEEE_F64LE") +
                            " size=" + std::to_string(H5Tget_size(ty.id)) + " ndims=3 shape=(" +
                            std::to_string(dims[0]) + "," + std::to_string(dims[1]) + "," +
                            std::to_string(dims[2]) + ") maxdims=unlimited chunk=(" + std::to_string(ch[0]) +
                            "," + std::to_string(ch[1]) + "," + std::to_string(ch[2]) +
                            ") fill=" + std::to_string(fv);
        }
        if (err.empty()) {
            const auto          want = expected_array(c, v);
            std::vector<double> got(want.size());
            auto                t0 = clk::now();
            const herr_t rc = H5Dread(d.id, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, got.data());
            read_s          = secs(t0, clk::now());
            if (rc < 0)
                err = "H5Dread failed";
            else if (std::memcmp(got.data(), want.data(), want.size() * sizeof(double)) != 0)
                err = "content mismatch (full array)";
            // Single value (last element) and a chunk-boundary-crossing slice, read independently.
            if (err.empty()) {
                const hsize_t start[3] = {exp[0] - 1, exp[1] - 1, exp[2] - 1}, one[3] = {1, 1, 1};
                h_t           fsp(H5Dget_space(d.id), H5Sclose);
                h_t           msp(H5Screate_simple(3, one, nullptr), H5Sclose);
                double        x = -99;
                if (H5Sselect_hyperslab(fsp.id, H5S_SELECT_SET, start, nullptr, one, nullptr) < 0 ||
                    H5Dread(d.id, H5T_NATIVE_DOUBLE, msp.id, fsp.id, H5P_DEFAULT, &x) < 0)
                    err = "single value read failed";
                else if (x != c.value(v, start))
                    err = "single value mismatch";
            }
            for (const auto &[st, ct] : c.slices) {
                if (!err.empty() || st[0] + ct[0] > exp[0] || st[1] + ct[1] > exp[1] ||
                    st[2] + ct[2] > exp[2])
                    continue;
                h_t                 fsp(H5Dget_space(d.id), H5Sclose);
                h_t                 msp(H5Screate_simple(3, ct.data(), nullptr), H5Sclose);
                std::vector<double> s(ct[0] * ct[1] * ct[2]);
                if (H5Sselect_hyperslab(fsp.id, H5S_SELECT_SET, st.data(), nullptr, ct.data(), nullptr) < 0 ||
                    H5Dread(d.id, H5T_NATIVE_DOUBLE, msp.id, fsp.id, H5P_DEFAULT, s.data()) < 0) {
                    err = "slice read failed";
                    break;
                }
                size_t i = 0;
                for (hsize_t a = 0; a < ct[0] && err.empty(); ++a)
                    for (hsize_t b = 0; b < ct[1] && err.empty(); ++b)
                        for (hsize_t z = 0; z < ct[2]; ++z) {
                            const hsize_t ix[3] = {st[0] + a, st[1] + b, st[2] + z};
                            if (s[i++] != c.value(v, ix)) {
                                err = "slice mismatch";
                                break;
                            }
                        }
            }
        }
    }
    tx.finish_reader();
    return err;
}

double
pct(std::vector<double> v, double p)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    const size_t k = size_t(std::ceil(p * double(v.size()))) - 1;
    return v[std::min(k, v.size() - 1)];
}

std::string
json_row(const row_t &r)
{
    char b[1600];
    std::snprintf(
        b, sizeof b,
        "{\"type\":\"commit\",\"version\":%d,\"commit\":\"%s\",\"parent\":\"%s\",\"scoped\":%s,\"dense_"
        "root\":%s,"
        "\"representation\":\"%s\",\"height\":%u,\"page_log2\":%u,\"eof\":%llu,\"eoa\":%llu,"
        "\"logical_changed_bytes\":%llu,\"open_s\":%.9f,\"write_s\":%.9f,\"close_s\":%.9f,\"decide_s\":%.9f,"
        "\"publish_s\":%.9f,\"free_s\":%.9f,\"store_bytes_before\":%lld,\"store_bytes_after\":%lld,"
        "\"delta_total\":%lld,\"delta_packs\":%lld,\"delta_nodes\":%lld,\"delta_commits\":%lld,"
        "\"new_packs\":%lld,\"new_nodes\":%lld,\"new_commits\":%lld}",
        r.version, r.commit.c_str(), r.parent.c_str(), r.scoped ? "true" : "false",
        r.dense_root ? "true" : "false",
        r.dense_root ? "dense_root" : (r.scoped ? "scoped_tree" : "legacy_tree"), r.height, r.page_log2,
        (unsigned long long)r.eof, (unsigned long long)r.eoa, (unsigned long long)r.changed_bytes, r.open,
        r.write, r.close, r.decide, r.publish, r.free_, (long long)r.before.total(),
        (long long)r.after.total(), (long long)(r.after.total() - r.before.total()),
        (long long)(r.after.packs - r.before.packs), (long long)(r.after.nodes - r.before.nodes),
        (long long)(r.after.commits - r.before.commits), (long long)(r.after.npacks - r.before.npacks),
        (long long)(r.after.nnodes - r.before.nnodes), (long long)(r.after.ncommits - r.before.ncommits));
    return b;
}

int
run_case(const case_t &c, const fs::path &out, bool keep)
{
    using namespace objstore;
    const fs::path root = out / ("store-" + c.name);
    check(fs::create_directories(root / "external") && mkdir((root / "journal").c_str(), 0700) == 0,
          "create directories (refusing to reuse)");
    const fs::path     store_dir = root / "store";
    std::vector<row_t> rows;
    std::ofstream      jl(out / ("report-" + c.name + ".jsonl"));
    std::string        summary;
    auto               say = [&](const std::string &s) {
        std::printf("%s\n", s.c_str());
        summary += s + "\n";
    };

    // Empty HDF5 image, produced by the stock sec2 driver (same as objperf base_image).
    std::vector<std::byte> image;
    {
        const auto base = root / "external/empty.h5";
        h_t        p(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
        check(H5Pset_fapl_sec2(p.id) >= 0, "sec2");
        h_t f(H5Fcreate(base.c_str(), H5F_ACC_EXCL, H5P_DEFAULT, p.id), H5Fclose);
        f.close();
        std::ifstream in(base, std::ios::binary);
        image.resize(fs::file_size(base));
        check(bool(in.read(reinterpret_cast<char *>(image.data()), image.size())), "read empty image");
        fs::remove(base);
    }
    std::string genesis_commit, image_commit;
    {
        auto backend = local_store_t::open({store_dir, root / "external", true});
        check(bool(backend), "open local store for genesis");
        auto journal = local_journal_t::open(root / "journal", {"objperf", {1}});
        check(bool(journal), "open journal for genesis");
        genesis_spec_t spec;
        spec.branch    = "main";
        spec.page_log2 = 12;
        auto g         = create_genesis(**backend, **journal, spec);
        check(g.status == publish_status_t::published, "create genesis");
        genesis_commit = hex(g.commit_id);
        engine_config_t cfg;
        cfg.map_policy = map_policy_t::scoped_adaptive;
        auto w         = session_t::open_branch_write(**backend, **journal, "main", cfg);
        check(bool(w), "open adaptive writer at genesis");
        check(bool((*w)->set_eoa(image.size())) && bool((*w)->write(0, image)), "stage empty image");
        auto p = (*w)->publish();
        check(p.status == publish_status_t::published, "publish empty image");
        image_commit = hex(p.commit_id);
    }
    store_t store;
    check(os_store_open(store_dir.c_str(), (root / "external").c_str(), &store.p) == OS_OK &&
              os_store_bind_journal(store.p, (root / "journal").c_str(), "objperf",
                                    "01000000000000000000000000000000") == OS_OK,
          "open native store");
    auto reader_backend = local_store_t::open_immutable_reader(store_dir);
    check(bool(reader_backend), "open immutable reader store");
    auto info_of = [&](const std::string &id) { return commit_info(**reader_backend, id); };

    jl << "{\"type\":\"run\",\"case\":\"" << c.name
       << "\",\"policy\":\"OS_MAP_SCOPED_ADAPTIVE\",\"page_log2\":12,"
       << "\"hdf5\":\"" << H5_VERS_INFO << "\",\"genesis_commit\":\"" << genesis_commit
       << "\",\"image_commit\":\"" << image_commit << "\",\"empty_image_bytes\":" << image.size()
       << ",\"steps\":" << c.steps << "}\n";
    for (const auto &[label, id] :
         {std::pair{"genesis", genesis_commit}, std::pair{"empty_image", image_commit}}) {
        const auto ci = info_of(id);
        say(std::string("pre-commit ") + label + " " + id.substr(0, 16) +
            " scoped=" + (ci.scoped ? "1" : "0") + " dense_root=" + (ci.dense_root ? "1" : "0") +
            " height=" + std::to_string(ci.height) + " eof=" + std::to_string(ci.eof));
    }

    std::vector<std::string>           commits;
    std::set<std::string>              seen;
    std::map<std::string, std::string> tips{{"main", image_commit}};
    auto                               fork_from_a = [&](const std::string &branch) {
        const auto  before = sizes(store_dir);
        const auto &a      = commits.front();
        txn_t       tx;
        os_info_t   info{};
        check(os_begin(store.p, OS_FORK, a.c_str(), branch.c_str(), nullptr, 1, &tx.p) == OS_OK &&
                                                os_decide(tx.p, 1) == OS_OK && os_publish(tx.p) == OS_OK && os_info(tx.p, &info) == OS_OK &&
                                                info.state == OS_PUBLISHED && info.attempted == a && os_free(&tx.p) == OS_OK,
                                            "fork from A");
        const auto after = sizes(store_dir);
        check(after.packs == before.packs && after.nodes == before.nodes && after.commits == before.commits &&
                                                after.ncommits == before.ncommits,
                                            "fork added immutable objects");
        tips.emplace(branch, a);
        jl << "{\"type\":\"fork\",\"branch\":\"" << branch << "\",\"commit\":\"" << a
           << "\",\"store_bytes_before\":" << before.total() << ",\"store_bytes_after\":" << after.total()
           << ",\"delta_total\":" << after.total() - before.total() << ",\"new_commits\":0}\n";
    };
    auto publish_version = [&](int v) {
        const std::string branch = c.branches.empty() ? "main" : c.branches.at(v);
        if (!tips.contains(branch))
            fork_from_a(branch);
        auto &parent = tips.at(branch);
        row_t r{};
        r.version       = v;
        r.before        = sizes(store_dir);
        r.changed_bytes = c.changed(v);
        txn_t tx;
        auto  t0      = clk::now();
        hid_t file    = tx.open(store.p, true, branch.c_str(), OS_MAP_SCOPED_ADAPTIVE, 0);
        r.open        = secs(t0, clk::now());
        auto       tw = clk::now();
        const auto d  = c.dims(v);
        if (!v) {
            std::vector<hsize_t> maxdims(d.size(), H5S_UNLIMITED);
            h_t                  sp(H5Screate_simple(d.size(), d.data(), maxdims.data()), H5Sclose);
            h_t                  pl(H5Pcreate(H5P_DATASET_CREATE), H5Pclose);
            check(H5Pset_chunk(pl.id, d.size(), c.chunk.data()) >= 0, "set chunk");
            check(H5Pset_fill_value(pl.id, H5T_NATIVE_DOUBLE, &c.fill) >= 0, "set fill");
            for (size_t i = 0; i < c.names.size(); ++i) {
                h_t ds(H5Dcreate2(file, c.names[i].c_str(), c.dtype, sp.id, H5P_DEFAULT, pl.id, H5P_DEFAULT),
                       H5Dclose);
                if (c.assign)
                    c.assign(v, i, ds.id);
                else {
                    const auto initial = expected_array(c, 0);
                    check(H5Dwrite(ds.id, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, initial.data()) >=
                              0,
                          "initial write");
                }
                ds.close();
            }
        }
        else if (c.assign) {
            for (size_t i = 0; i < c.names.size(); ++i) {
                h_t ds(H5Dopen2(file, c.names[i].c_str(), H5P_DEFAULT), H5Dclose);
                c.assign(v, i, ds.id);
                ds.close();
            }
        }
        else {
            h_t ds(H5Dopen2(file, "/data", H5P_DEFAULT), H5Dclose);
            check(H5Dset_extent(ds.id, d.data()) >= 0, "H5Dset_extent");
            c.edit(v, ds.id, file);
            ds.close();
        }
        auto written = clk::now();
        r.write      = secs(tw, written);
        check(os_close(tx.p) == OS_OK, "os_close");
        auto closed = clk::now();
        r.close     = secs(written, closed);
        check(os_decide(tx.p, 1) == OS_OK, "os_decide");
        auto decided = clk::now();
        r.decide     = secs(closed, decided);
        auto st      = os_publish(tx.p);
        auto pub     = clk::now();
        r.publish    = secs(decided, pub);
        os_info_t info{};
        check(os_info(tx.p, &info) == OS_OK, "os_info");
        if (st != OS_OK || info.state != OS_PUBLISHED || !info.attempted[0])
            fail("os_publish failed at version " + std::to_string(v) + " status=" + std::to_string(st) +
                 " state=" + std::to_string(info.state) + " code=" + info.code + " reason=" + info.reason);
        auto fr = clk::now();
        check(os_free(&tx.p) == OS_OK, "os_free");
        r.free_  = secs(fr, clk::now());
        r.after  = sizes(store_dir);
        r.commit = info.attempted;
        r.eof    = info.eof;
        r.eoa    = info.eoa;
        if (!c.stages.empty())
            jl << "{\"type\":\"stage\",\"version\":" << v << ",\"stage\":\"" << c.stages.at(v)
               << "\",\"branch\":\"" << branch
               << "\",\"new_version_created\":" << (r.commit != parent ? "true" : "false")
               << ",\"fill\":" << c.fill << "}\n";
        check(seen.insert(r.commit).second, "duplicate commit");
        const auto ci = info_of(r.commit);
        r.parent      = ci.parent_id ? hex(*ci.parent_id) : "";
        check(r.parent == parent, "commit parent is not the previous commit");
        parent       = r.commit;
        r.scoped     = ci.scoped;
        r.dense_root = ci.dense_root;
        r.height     = ci.height;
        r.page_log2  = ci.page_log2;
        commits.push_back(r.commit);
        rows.push_back(r);
        jl << json_row(r) << "\n";
        if (!c.touched.empty())
            jl << "{\"type\":\"edit\",\"version\":" << v << ",\"chunks_per_dataset\":" << c.touched[v]
               << "}\n";
        jl.flush();
    };

    int  first_fallback = -1;
    auto t_all          = clk::now();
    for (int v = 0; v <= c.steps; ++v) {
        publish_version(v);
        if (first_fallback < 0 && !rows.back().dense_root)
            first_fallback = v;
    }
    const double total_s = secs(t_all, clk::now());
    rusage       ru{};
    getrusage(RUSAGE_SELF, &ru);

    // Limit large, padded column histories to one reader mode and at most four versions.
    std::mt19937_64                                 rng(17);
    const std::vector<std::pair<const char *, int>> samples = {
        {"first", 0},
        {"middle", (c.steps + 1) / 2},
        {"latest", c.steps},
        {"random", std::uniform_int_distribution<int>(0, c.steps)(rng)}};
    if (c.history)
        for (auto [label, v] : samples)
            read_model(store.p, c, v, commits[v], 0, jl, label, &rng);
    const bool    large = c.dtype == H5T_IEEE_F32LE && c.branches.empty();
    const int     modes = large ? 1 : 2;
    std::set<int> versions;
    if (large && c.steps > 3) {
        for (auto [label, v] : samples)
            versions.insert(v);
    }
    else
        for (int v = 0; v <= c.steps; ++v)
            versions.insert(v);
    int                 failures = 0;
    std::string         evidence;
    std::vector<double> reads[2];
    for (int mode = 0; mode < modes; ++mode)
        for (int v : versions) {
            double      rs = 0;
            std::string e;
            try {
                if (c.assign) {
                    rs = read_model(store.p, c, v, commits[v], mode, jl);
                    if (v == c.steps && !c.branches.empty())
                        evidence = "float32 (2,15220,2) chunks (300,100,2)";
                    else if (v == c.steps)
                        evidence = large ? "float32 (2,15220,2) chunks (600,2,4)"
                                         : "3 x float64 (5000) chunks (1000)";
                }
                else
                    e = verify_one(store.p, c, v, commits[v], mode, rs,
                                   v == c.steps && !mode ? &evidence : nullptr);
            }
            catch (const std::exception &x) {
                e = std::string("exception: ") + x.what();
            }
            reads[mode].push_back(rs);
            jl << "{\"type\":\"verify\",\"mode\":\"" << (mode == 0 ? "cached256" : "uncached")
               << "\",\"version\":" << v << ",\"commit\":\"" << commits[size_t(v)]
               << "\",\"ok\":" << (e.empty() ? "true" : "false") << ",\"read_s\":" << rs
               << (e.empty() ? "" : ",\"error\":\"" + e + "\"") << "}\n";
            if (!e.empty()) {
                ++failures;
                say("VERIFY FAIL mode=" + std::to_string(mode) + " version=" + std::to_string(v) + ": " + e);
            }
        }
    // Branch ref points at the final commit. Read it through a regular store after the native store is freed.
    reader_backend->reset();
    check(os_store_free(&store.p) == OS_OK, "free native store");
    {
        auto again = local_store_t::open({store_dir, root / "external", false});
        check(bool(again), "reopen for tip checks");
        for (const auto &[branch, tip] : tips) {
            auto       ref = read_ref(**again, branch);
            const bool ok  = ref && hex(ref->head.tip_commit_id) == tip;
            jl << "{\"type\":\"tip\",\"branch\":\"" << branch << "\",\"expected\":\"" << tip
               << "\",\"ok\":" << (ok ? "true" : "false") << "}\n";
            if (!ok)
                ++failures;
            say("ref " + branch + " expected " + tip.substr(0, 16) + (ok ? " (ok)" : " (FAIL)"));
        }
    }

    std::vector<double> ph[6];
    int                 dense = 0, fall = 0;
    for (size_t i = 1; i < rows.size(); ++i) {
        ph[0].push_back(rows[i].open);
        ph[1].push_back(rows[i].write);
        ph[2].push_back(rows[i].close);
        ph[3].push_back(rows[i].decide);
        ph[4].push_back(rows[i].publish);
        ph[5].push_back(rows[i].free_);
    }
    for (const auto &r : rows)
        (r.dense_root ? dense : fall) += 1;
    const auto fin = sizes(store_dir);
    int64_t    chg = 0;
    for (const auto &r : rows)
        chg += int64_t(r.changed_bytes);
    char b[512];
    say("case=" + c.name + " policy=OS_MAP_SCOPED_ADAPTIVE page=4096 versions=" +
        std::to_string(c.steps + 1) + " (changes after creation: " + std::to_string(c.steps) + ")");
    say("evidence(final): " + evidence);
    say("commits dense_root=" + std::to_string(dense) + " other_scoped=" + std::to_string(fall) +
        " first_fallback_version=" +
        (first_fallback < 0 ? std::string("none") : std::to_string(first_fallback)));
    if (first_fallback >= 0) {
        const auto &fr = rows[size_t(first_fallback)];
        say("first fallback: version " + std::to_string(first_fallback) + " commit " +
            fr.commit.substr(0, 16) + " scoped=" + (fr.scoped ? "1" : "0") +
            " dense_root=0 height=" + std::to_string(fr.height) + " eof=" + std::to_string(fr.eof) +
            " delta_bytes=" + std::to_string(fr.after.total() - fr.before.total()));
    }
    const char *names[6] = {"open", "write+extent", "close", "decide", "publish", "free"};
    for (int i = 0; i < 6; ++i) {
        std::snprintf(b, sizeof b, "  %-13s median %.6f s  p95 %.6f s (versions 1..%d)", names[i],
                      pct(ph[i], .5), pct(ph[i], .95), c.steps);
        say(b);
    }
    // Before / after fallback comparison on publish time and bytes added.
    if (first_fallback > 0) {
        auto avg = [&](int lo, int hi, auto f) {
            double s = 0;
            int    n = 0;
            for (int i = lo; i < hi && i < int(rows.size()); ++i)
                s += f(rows[size_t(i)]), ++n;
            return n ? s / n : 0.0;
        };
        auto dbytes = [](const row_t &r) { return double(r.after.total() - r.before.total()); };
        auto pubs   = [](const row_t &r) { return r.publish; };
        std::snprintf(b, sizeof b,
                      "  before fallback (versions 1..%d): mean publish %.6f s, mean bytes added %.0f; "
                      "from fallback (%d..%d): mean publish %.6f s, mean bytes added %.0f",
                      first_fallback - 1, avg(1, first_fallback, pubs), avg(1, first_fallback, dbytes),
                      first_fallback, c.steps, avg(first_fallback, c.steps + 1, pubs),
                      avg(first_fallback, c.steps + 1, dbytes));
        say(b);
    }
    std::snprintf(b, sizeof b,
                  "retained store bytes %lld (packs %lld in %lld files, nodes %lld in %lld, commits %lld in "
                  "%lld, other "
                  "%lld); logical bytes assigned %lld; total publish loop %.3f s; peak RSS %ld KiB",
                  (long long)fin.total(), (long long)fin.packs, (long long)fin.npacks, (long long)fin.nodes,
                  (long long)fin.nnodes, (long long)fin.commits, (long long)fin.ncommits,
                  (long long)fin.other, (long long)chg, total_s, ru.ru_maxrss);
    say(b);
    for (int mode = 0; mode < modes; ++mode) {
        std::snprintf(b, sizeof b, "  full read (%s) median %.6f s p95 %.6f s",
                      mode == 0 ? "cached256" : "uncached", pct(reads[mode], .5), pct(reads[mode], .95));
        say(b);
    }
    say("verification: " + std::to_string(modes * versions.size() + (c.history ? samples.size() : 0)) +
        " exact-commit reopens, failures=" + std::to_string(failures));
    jl << "{\"type\":\"summary\",\"failures\":" << failures << ",\"first_fallback\":" << first_fallback
       << ",\"dense_commits\":" << dense << ",\"non_dense_commits\":" << fall
       << ",\"retained_bytes\":" << fin.total() << ",\"peak_rss_kib\":" << ru.ru_maxrss << "}\n";
    std::ofstream(out / ("summary-" + c.name + ".txt")) << summary;
    (void)keep;
    return failures ? 1 : 0;
}

} // namespace

int
main(int argc, char **argv)
try {
    std::string out_s = "shaw-append-out", which = "both";
    int         steps = -1;
    bool        keep  = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--out=", 0) == 0)
            out_s = a.substr(6);
        else if (a.rfind("--case=", 0) == 0)
            which = a.substr(7);
        else if (a.rfind("--steps=", 0) == 0)
            steps = std::stoi(a.substr(8));
        else if (a == "--keep")
            keep = true;
        else {
            std::fprintf(stderr, "usage: append [--out=DIR] "
                                 "[--case=append|resize|both|recent10|recent1000|sparse30|full|regrow|reuse] "
                                 "[--steps=N] [--keep]\n");
            return 2;
        }
    }
    const fs::path out = fs::absolute(out_s);
    fs::create_directories(out);
    unsigned maj, min, rel;
    H5get_libversion(&maj, &min, &rel);
    std::printf("HDF5 library %u.%u.%u, hardware threads %u\n", maj, min, rel,
                std::thread::hardware_concurrency());

    if (which == "regrow") {
        int rc = run_case(regrow(0), out, keep);
        return rc | run_case(regrow(-7), out, keep);
    }
    if (which == "reuse")
        return run_case(columns(true, 5, true), out, keep);
    if (which == "recent10" || which == "recent1000")
        return run_case(recent(which == "recent10" ? 10 : 1000, steps < 0 ? 100 : steps), out, keep);
    if (which == "sparse30" || which == "full")
        return run_case(columns(which == "sparse30", steps < 0 ? 3 : steps), out, keep);
    if (which != "append" && which != "resize" && which != "both")
        fail("unknown case");
    int rc = 0;
    if (which == "append" || which == "both") {
        case_t c;
        c.history = true;
        c.name    = "append";
        c.chunk   = {600, 2, 4};
        c.fill    = 0.0;
        c.steps   = steps < 0 ? 99 : steps;
        c.dims    = [](int v) { return std::vector<hsize_t>{1, hsize_t(10 * (v + 1)), 2}; };
        // Column y holds y / 10 (integer division): the initial zeros are columns 0..9, step i assigns i to
        // the ten new columns 10*i .. 10*i+9.
        c.value   = [](int, const hsize_t *ix) { return double(ix[1] / 10); };
        c.changed = [](int v) { return uint64_t(v ? 10 * 2 * sizeof(double) : 10 * 2 * sizeof(double)); };
        c.edit    = [](int v, hid_t ds, hid_t) {
            const hsize_t       start[3] = {0, hsize_t(10 * v), 0}, cnt[3] = {1, 10, 2};
            std::vector<double> vals(20, double(v));
            h_t                 fsp(H5Dget_space(ds), H5Sclose);
            h_t                 msp(H5Screate_simple(3, cnt, nullptr), H5Sclose);
            check(H5Sselect_hyperslab(fsp.id, H5S_SELECT_SET, start, nullptr, cnt, nullptr) >= 0, "select");
            check(H5Dwrite(ds, H5T_NATIVE_DOUBLE, msp.id, fsp.id, H5P_DEFAULT, vals.data()) >= 0,
                     "H5Dwrite tail");
        };
        c.slices = {{{0, 1, 0}, {1, 6, 2}}, {{0, 3, 0}, {1, 7, 2}}};
        rc |= run_case(c, out, keep);
    }
    if (which == "resize" || which == "both") {
        case_t c;
        c.name  = "resize";
        c.chunk = {300, 100, 2};
        c.fill  = -7.5; // Nonzero so that a missing fill is visible; upstream uses the default 0.
        c.steps = 1;
        c.dims  = [](int v) {
            return v ? std::vector<hsize_t>{3, 15222, 2} : std::vector<hsize_t>{2, 15220, 2};
        };
        c.value = [](int v, const hsize_t *ix) {
            return (v == 0 || (ix[0] < 2 && ix[1] < 15220)) ? 0.0 : -7.5;
        };
        c.changed = [](int v) { return uint64_t(v ? 0 : 2ull * 15220 * 2 * sizeof(double)); };
        c.edit    = [](int, hid_t, hid_t) {};
        c.slices  = {{{0, 95, 0}, {2, 10, 2}}, {{1, 15215, 0}, {2, 7, 2}}, {{2, 0, 0}, {1, 5, 2}}};
        rc |= run_case(c, out, keep);
    }
    return rc;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "append failed: %s\n", e.what());
    return 1;
}
