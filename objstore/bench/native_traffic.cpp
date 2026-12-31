// M7.9a.3/.4: offline accounting of one native HDF5 read-then-update workload on a local store.
// Joins three layers per phase: logical dataset calls (counted here, around H5Dread and H5Dwrite),
// VFD callbacks and engine-to-store requests (both from the existing native test hooks). Counts only.
// No network, no credentials. See docs/history/m79a-native-traffic.md for the columns and the limits.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "native_hooks.hpp"
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore_vfd.h"
#include "test_binding.hpp"
#include "test_map.h"

namespace {
using namespace objstore;
namespace fs = std::filesystem;
namespace nt = objstore::native_test;
using steady = std::chrono::steady_clock;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x))                                                                                            \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #x);      \
    } while (0)

// Bounded on purpose: a 256 KiB contiguous int32 dataset, two 2 KiB edits, a few reads.
constexpr hsize_t elements = 65536, slab_start = 39800, slab_count = 1024;
constexpr hsize_t edits[2][2] = {{1000, 512}, {40000, 512}};
constexpr size_t  word        = sizeof(int32_t);

int32_t
original(hsize_t i)
{
    return int32_t(i * 7 + 1);
}

int32_t
updated(hsize_t i)
{
    for (const auto &e : edits)
        if (i >= e[0] && i < e[0] + e[1])
            return -int32_t(i) - 1;
    return original(i);
}

using value_t = int32_t (*)(hsize_t);

enum kind_t { logical, vfd, store };
const char *const kind_names[] = {"logical", "vfd", "store"};

struct cell_t {
    uint64_t calls{}, bytes{}, stored{};
};

struct run_t {
    std::vector<std::string>                               phases;
    std::map<std::tuple<size_t, int, std::string>, cell_t> cells;
    std::map<std::string, std::chrono::nanoseconds>        elapsed;
    steady::time_point                                     since;

    size_t
    index(const std::string &phase)
    {
        for (size_t i = 0; i < phases.size(); ++i)
            if (phases[i] == phase)
                return i;
        phases.push_back(phase);
        return phases.size() - 1;
    }
    void
    add(const std::string &phase, kind_t kind, const std::string &name, uint64_t bytes, uint64_t stored = 0)
    {
        auto &c = cells[{index(phase), kind, name}];
        ++c.calls;
        c.bytes += bytes;
        c.stored += stored;
    }
    void
    stop()
    {
        if (!nt::trace().phase.empty())
            elapsed[nt::trace().phase] += steady::now() - since;
    }
    void
    enter(const std::string &phase)
    {
        stop();
        index(phase);
        nt::trace().phase = phase;
        since             = steady::now();
    }
    uint64_t
    sum(kind_t kind, const std::string &phase, const std::string &name, bool bytes = true) const
    {
        uint64_t total = 0;
        for (const auto &[k, c] : cells)
            if (std::get<1>(k) == kind && phases[std::get<0>(k)] == phase && std::get<2>(k) == name)
                total += bytes ? c.bytes : c.calls;
        return total;
    }
    uint64_t
    sum_prefix(kind_t kind, const std::string &phase, const std::string &prefix, bool bytes = true) const
    {
        uint64_t total = 0;
        for (const auto &[k, c] : cells)
            if (std::get<1>(k) == kind && phases[std::get<0>(k)] == phase &&
                std::get<2>(k).starts_with(prefix))
                total += bytes ? c.bytes : c.calls;
        return total;
    }
    uint64_t
    sum_any(kind_t kind, const std::string &phase, const std::string &prefix) const
    {
        return sum_prefix(kind, phase, prefix, false);
    }
    // Total over every phase.
    uint64_t
    total(kind_t kind, const std::string &prefix, bool bytes = false) const
    {
        uint64_t t = 0;
        for (const auto &p : phases)
            t += sum_prefix(kind, p, prefix, bytes);
        return t;
    }
};

const char *
type_name(H5FD_mem_t t)
{
    switch (t) {
        case H5FD_MEM_DEFAULT:
            return "DEFAULT";
        case H5FD_MEM_SUPER:
            return "SUPER";
        case H5FD_MEM_BTREE:
            return "BTREE";
        case H5FD_MEM_DRAW:
            return "DRAW";
        case H5FD_MEM_GHEAP:
            return "GHEAP";
        case H5FD_MEM_LHEAP:
            return "LHEAP";
        case H5FD_MEM_OHDR:
            return "OHDR";
        default:
            return "OTHER";
    }
}

const char *
kind_label(immutable_kind_t k)
{
    return k == immutable_kind_t::pack ? "pack" : k == immutable_kind_t::node ? "node" : "commit";
}

hid_t
valid(hid_t id)
{
    CHECK(id >= 0);
    return id;
}

void
slab_io(run_t &run, hid_t d, hsize_t start, hsize_t count, std::vector<int32_t> &data, bool write)
{
    auto space = valid(H5Dget_space(d));
    auto mem   = valid(H5Screate_simple(1, &count, nullptr));
    CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, &start, nullptr, &count, nullptr) >= 0);
    CHECK(data.size() == count);
    if (write)
        CHECK(H5Dwrite(d, H5T_NATIVE_INT32, mem, space, H5P_DEFAULT, data.data()) >= 0);
    else
        CHECK(H5Dread(d, H5T_NATIVE_INT32, mem, space, H5P_DEFAULT, data.data()) >= 0);
    run.add(nt::trace().phase, logical, write ? "H5Dwrite" : "H5Dread", count * word);
    CHECK(H5Sclose(mem) >= 0 && H5Sclose(space) >= 0);
}

void
check_values(const std::vector<int32_t> &data, hsize_t start, value_t expect)
{
    for (size_t i = 0; i < data.size(); ++i)
        CHECK(data[i] == expect(start + i));
}

// Owned HDF5 handle, closed on unwind. close() is the checked normal-path close.
struct h5_guard_t {
    hid_t id{-1};
    herr_t (*closer)(hid_t);
    h5_guard_t(hid_t i, herr_t (*c)(hid_t)) : id(i), closer(c)
    {
    }
    h5_guard_t(const h5_guard_t &)            = delete;
    h5_guard_t &operator=(const h5_guard_t &) = delete;
    ~h5_guard_t()
    {
        if (id >= 0)
            closer(id);
    }
    operator hid_t() const
    {
        return id;
    }
    void
    close()
    {
        const hid_t i = id;
        id            = -1;
        CHECK(closer(i) >= 0);
    }
};

// keep_dir, when set and true, says a transaction could not be released. Its journal may be live,
// so the store and the directory under it must outlive the process unwind.
struct store_guard_t {
    os_store_t *&s;
    const bool  *keep_dir{nullptr};
    ~store_guard_t()
    {
        if (s && !(keep_dir && *keep_dir))
            os_store_free(&s);
    }
};

// Unwind-only cleanup of a transaction (and the dataset opened through it) that is still live. The
// file id from os_open is borrowed from the transaction and is never closed here.
struct txn_guard_t {
    os_txn_t *&t;
    hid_t      d{-1};
    bool      *keep_dir{nullptr};
    ~txn_guard_t()
    {
        if (!t)
            return;
        if (d >= 0)
            H5Dclose(d);
        os_info_t i;
        auto      query = [&] { return os_info(t, &i) == OS_OK; };
        if (query() && (i.state == OS_OPENING || i.state == OS_ACTIVE))
            os_close(t);
        if (query() && i.state == OS_FAILED)
            os_release(t); // drops the retained primary file attachment
        if (query() &&
            (i.state == OS_READY || i.state == OS_CLOSED || i.state == OS_ELIGIBLE || i.state == OS_FAILED))
            os_abort(t);
        if (query() && i.state == OS_UNRESOLVED)
            os_detach(t);
        os_free(&t);
        if (t && keep_dir)
            *keep_dir = true;
    }
};

os_txn_t *
begin(os_store_t *store, os_mode_t mode, const std::string &selector, os_info_t &info)
{
    os_txn_t   *t{};
    txn_guard_t guard{t};
    CHECK(test_begin(store, mode, selector.c_str(), nullptr, "logical.h5", 0, &t) == OS_OK);
    CHECK(os_info(t, &info) == OS_OK && info.state == OS_READY);
    auto out = t;
    t        = nullptr; // disarm: the caller owns the transaction now
    return out;
}

hid_t
open(os_txn_t *t, hid_t &file)
{
    h5_guard_t p(valid(H5Pcreate(H5P_FILE_ACCESS)), H5Pclose); // a leaked FAPL keeps the borrow on t
    CHECK(H5Pset_fapl_objstore(p, t) >= 0 && os_open(t, p, &file) == OS_OK);
    p.close();
    return valid(H5Dopen2(file, "data", H5P_DEFAULT));
}

// Full read and one slab read. The slab straddles an edit, so the old and new views differ in it.
void
read_session(run_t &run, os_store_t *store, os_mode_t mode, const std::string &selector, const char *tag,
             value_t expect)
{
    const std::string t_ = tag;
    os_info_t         info;
    run.enter(t_ + "_begin");
    auto txn = begin(store, mode, selector, info);
    run.enter(t_ + "_open");
    hid_t file{};
    auto  d = open(txn, file);
    run.enter(t_ + "_full");
    std::vector<int32_t> all(elements);
    slab_io(run, d, 0, elements, all, false);
    check_values(all, 0, expect);
    run.enter(t_ + "_slab");
    std::vector<int32_t> part(slab_count);
    slab_io(run, d, slab_start, slab_count, part, false);
    check_values(part, slab_start, expect);
    run.enter(t_ + "_close");
    CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    run.enter(t_ + "_release");
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
}

haddr_t
setup(const fs::path &dir, hsize_t n = elements)
{
    fs::create_directories(dir / "external");
    const auto base = dir / "external" / "base.h5";
    auto       p    = valid(H5Pcreate(H5P_FILE_ACCESS));
    CHECK(H5Pset_fapl_sec2(p) >= 0);
    auto f = valid(H5Fcreate(base.c_str(), H5F_ACC_EXCL, H5P_DEFAULT, p));
    CHECK(H5Pclose(p) >= 0);
    auto space = valid(H5Screate_simple(1, &n, nullptr));
    auto d     = valid(H5Dcreate2(f, "data", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    std::vector<int32_t> v(n);
    for (hsize_t i = 0; i < n; ++i)
        v[i] = original(i);
    CHECK(H5Dwrite(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data()) >= 0);
    const auto offset = H5Dget_offset(d);
    CHECK(offset != HADDR_UNDEF);
    CHECK(H5Dclose(d) >= 0 && H5Sclose(space) >= 0 && H5Fclose(f) >= 0);

    std::ifstream          in(base, std::ios::binary);
    std::vector<std::byte> bytes(fs::file_size(base));
    CHECK(!bytes.empty() && in.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    auto digest = sha256(bytes);
    CHECK(digest);
    auto lineage = local_store_t::open({dir / "lineage", dir / "external", true});
    CHECK(lineage);
    auto           journal = objstore_test::native_journal(dir);
    genesis_spec_t spec;
    spec.branch = "main";
    spec.base   = commit_base_binding_t{"base.h5", {}, bytes.size(), *digest};
    CHECK(create_genesis(**lineage, *journal, spec).status == publish_status_t::published);
    return offset;
}

void
aggregate(run_t &run)
{
    const auto &log = nt::trace();
    CHECK(!log.lost);
    for (const auto &e : log.events) {
        std::string name = e.op;
        uint64_t    n    = 0;
        if (e.op == "read" || e.op == "write") {
            name += std::string("_") + type_name(e.type);
            n = e.result == 0 ? e.length : 0;
        }
        run.add(e.phase, vfd, name, n);
    }
    for (const auto &r : log.requests) {
        // Every request in this workload is expected to succeed. A failed request or an
        // unsuccessful receipt or ref outcome would make the counts describe something else.
        CHECK(!r.threw && r.error == errc_t::ok);
        if (r.op.starts_with("put_immutable"))
            CHECK(r.receipt && r.receipt->size == r.length);
        if (r.op == "put_ref")
            CHECK(r.outcome && *r.outcome == cas_outcome_t::ok && !r.version.empty());
        std::string name = r.op;
        if (r.kind)
            name += std::string("_") + std::string(kind_label(*r.kind));
        const bool put = r.op.starts_with("put_");
        if (name == "put_immutable_node" || name == "get_immutable_node")
            CHECK(valid_node_size(put ? r.length : r.bytes.size()));
        run.add(r.phase, store, name, put ? r.length : r.bytes.size(),
                put && r.receipt && r.receipt->created ? r.length : 0);
    }
}

// Structural properties that hold by construction, not by speed.
void
validate(const run_t &run)
{
    const std::vector<std::string> readers{"base", "new", "old"};
    for (const auto &r : readers) {
        for (const char *s : {"_begin", "_open", "_full", "_slab", "_close", "_release"}) {
            const auto p = r + s;
            CHECK(run.sum_any(store, p, "put_") == 0);
            CHECK(run.sum(vfd, p, "write_DRAW", false) == 0 && run.sum_prefix(vfd, p, "write_", false) == 0);
        }
        CHECK(run.sum(logical, r + "_full", "H5Dread") == elements * word);
        CHECK(run.sum(logical, r + "_slab", "H5Dread") == slab_count * word);
        // Raw data comes through the driver and from the store, never fewer bytes than the application got.
        for (const char *s : {"_full", "_slab"}) {
            const auto p = r + s;
            CHECK(run.sum(vfd, p, "read_DRAW") >= run.sum(logical, p, "H5Dread"));
            CHECK(run.sum_prefix(store, p, "get_") >= 1 || run.sum(vfd, p, "read_DRAW") > 0);
        }
        // The full read is the first data access of the session, so it must reach the store.
        CHECK(run.sum_any(store, r + "_full", "get_") >= 1);
        CHECK(run.sum_prefix(store, r + "_full", "get_") > 0);
    }
    CHECK(run.sum(logical, "update_write", "H5Dwrite") == (edits[0][1] + edits[1][1]) * word);
    CHECK(run.sum(logical, "update_write", "H5Dwrite", false) == 2);
    // The driver may defer raw writes (for example in the sieve buffer) to the closing flush, so
    // the bytes are counted over the write and close phases together.
    CHECK(run.sum(vfd, "update_write", "write_DRAW") + run.sum(vfd, "update_close", "write_DRAW") >=
          run.sum(logical, "update_write", "H5Dwrite"));
    // One conditional ref update in total, only in the publication phase. Nodes and the commit
    // are never sent before it. Packs are never sent during the edits, only at close or publication.
    CHECK(run.total(store, "put_ref") == 1 && run.sum(store, "update_publish", "put_ref", false) == 1);
    CHECK(run.sum(store, "update_publish", "put_immutable_node", false) >= 1);
    CHECK(run.sum(store, "update_publish", "put_immutable_commit", false) == 1);
    CHECK(run.total(store, "put_immutable_node") ==
          run.sum(store, "update_publish", "put_immutable_node", false));
    CHECK(run.total(store, "put_immutable_commit") == 1);
    CHECK(run.total(store, "put_immutable_pack") ==
          run.sum(store, "update_close", "put_immutable_pack", false) +
              run.sum(store, "update_publish", "put_immutable_pack", false));
    CHECK(run.total(store, "put_immutable_pack") >= 1);
    for (const char *p : {"update_begin", "update_open", "update_write", "update_decide"})
        CHECK(run.sum_any(store, p, "put_") == 0);
    // Publication happens after the driver detached, so it never writes through the VFD.
    CHECK(run.sum(vfd, "update_publish", "write_DRAW", false) == 0);
}

std::string
csv(const run_t &run, bool timing)
{
    std::ostringstream out;
    out << "run,kind,phase,name,calls,bytes,stored_bytes" << (timing ? ",elapsed_ns" : "") << '\n';
    for (size_t p = 0; p < run.phases.size(); ++p) {
        for (int k = 0; k < 3; ++k)
            for (const auto &[key, c] : run.cells)
                if (std::get<0>(key) == p && std::get<1>(key) == k)
                    out << "native_read_update," << kind_names[k] << ',' << run.phases[p] << ','
                        << std::get<2>(key) << ',' << c.calls << ',' << c.bytes << ',' << c.stored
                        << (timing ? "," : "") << '\n';
        if (timing) {
            auto it = run.elapsed.find(run.phases[p]);
            out << "native_read_update,phase," << run.phases[p] << ",elapsed,0,0,0,"
                << (it == run.elapsed.end() ? 0 : it->second.count()) << '\n';
        }
    }
    return out.str();
}

std::string
amplification_csv(const run_t &run)
{
    const char        *policy = std::getenv("OBJSTORE_TEST_MAP");
    std::ostringstream out;
    out << "policy,scope,direction,logical_calls,logical_bytes,get_calls,get_bytes,put_calls,put_bytes,"
           "stat_calls,created_immutable_bytes,byte_amplification\n";
    out << std::setprecision(17);
    for (const std::string scope :
         {"base_full", "base_slab", "update", "new_full", "new_slab", "old_full", "old_slab"}) {
        const bool write = scope == "update";
        cell_t     app, gets, puts;
        uint64_t   stats = 0;
        for (const auto &[key, c] : run.cells) {
            const auto &[index, kind, name] = key;
            const auto &phase               = run.phases[index];
            // All update_* phases belong to the edits, including close and publication.
            if (write ? !phase.starts_with("update_") : phase != scope)
                continue;
            if (kind == logical && name == (write ? "H5Dwrite" : "H5Dread")) {
                app.calls += c.calls;
                app.bytes += c.bytes;
            }
            else if (kind == store && name.starts_with("get_")) {
                gets.calls += c.calls;
                gets.bytes += c.bytes;
            }
            else if (kind == store && name.starts_with("put_")) {
                puts.calls += c.calls;
                puts.bytes += c.bytes;
                if (name.starts_with("put_immutable"))
                    puts.stored += c.stored;
            }
            else if (kind == store && name.starts_with("stat_"))
                stats += c.calls;
        }
        out << (policy ? policy : "fixed") << ',' << scope << ',' << (write ? "write" : "read") << ','
            << app.calls << ',' << app.bytes << ',' << gets.calls << ',' << gets.bytes << ',' << puts.calls
            << ',' << puts.bytes << ',' << stats << ',' << puts.stored << ',';
        if (app.bytes)
            out << static_cast<double>(write ? puts.bytes : gets.bytes) / app.bytes;
        out << '\n';
    }
    return out.str();
}

// Hand-counted cells distinguish submitted from created bytes and exercise both directions
// even when the real workload has no puts during reads or no traffic at release.
void
check_amplification()
{
    run_t sample;
    sample.add("base_open", store, "get_external_range", 100);
    sample.add("base_full", logical, "H5Dread", 8);
    sample.add("base_full", logical, "H5Dwrite", 32);
    sample.add("base_full", vfd, "read_DRAW", 80);
    sample.add("base_full", store, "get_external_range", 5);
    sample.add("base_full", store, "get_external_range", 7);
    sample.add("base_full", store, "put_ref", 3);
    sample.add("base_slab", logical, "H5Dread", 0);
    sample.add("base_slab", store, "get_immutable_pack", 9);
    sample.add("update_begin", store, "get_ref", 2);
    sample.add("update_open", store, "stat_external", 0);
    sample.add("update_write", logical, "H5Dwrite", 3);
    sample.add("update_write", logical, "H5Dwrite", 5);
    sample.add("update_write", logical, "H5Dread", 64);
    sample.add("update_write", store, "get_external_range", 11);
    sample.add("update_close", store, "put_immutable_pack", 10, 10);
    sample.add("update_decide", store, "stat_immutable_pack", 0);
    sample.add("update_publish", store, "put_immutable_node", 4, 4);
    sample.add("update_publish", store, "put_immutable_node", 4);
    sample.add("update_publish", store, "put_ref", 2);
    sample.add("update_release", store, "get_ref", 3);
    sample.add("new_full", logical, "H5Dread", 4);
    sample.add("new_slab", logical, "H5Dread", 2);
    sample.add("old_full", logical, "H5Dread", 16);
    sample.add("old_slab", logical, "H5Dread", 1);

    const auto        *map    = std::getenv("OBJSTORE_TEST_MAP");
    const std::string  policy = map && !std::strcmp(map, "hybrid") ? "hybrid" : "fixed";
    std::istringstream rows(amplification_csv(sample));
    std::string        line;
    CHECK(std::getline(rows, line));
    for (const char *expected : {",base_full,read,1,8,2,12,1,3,0,0,1.5", ",base_slab,read,1,0,1,9,0,0,0,0,",
                                 ",update,write,2,8,3,16,4,20,2,14,2.5", ",new_full,read,1,4,0,0,0,0,0,0,0",
                                 ",new_slab,read,1,2,0,0,0,0,0,0,0", ",old_full,read,1,16,0,0,0,0,0,0,0",
                                 ",old_slab,read,1,1,0,0,0,0,0,0,0"})
        CHECK(std::getline(rows, line) && line == policy + expected);
    CHECK(!std::getline(rows, line));
}

// M7.9b.1 uses a single logical write in a fresh six MiB contiguous dataset.
constexpr hsize_t  sweep_elements = 6 * k_extent_bytes / word;
constexpr unsigned sweep_sizes[]  = {4,    64,    512,   1024,   2048,    4096,
                                     8192, 16384, 65536, 262144, 1048576, 4194304};

using write_list_t = std::vector<std::pair<uint64_t, unsigned>>;

struct sweep_t {
    unsigned bytes{}, shift{};
    // Byte offset from the first file address and length of each H5Dwrite, in call order. Empty
    // means the single write of `bytes` used by M7.9b.1.
    write_list_t writes{};
    haddr_t      offset{}, address{};
    uint64_t     extents{}, transaction_ns{};

    hsize_t
    start() const
    {
        return (address - offset) / word;
    }
    write_list_t
    plan() const
    {
        if (!writes.empty())
            return writes;
        write_list_t one;
        one.emplace_back(0, bytes);
        return one;
    }
};

// The writes must be ascending, disjoint, whole elements, and add up to the stated logical bytes.
void
check_plan(const sweep_t &s)
{
    uint64_t end = 0, total = 0;
    for (const auto &w : s.plan()) {
        CHECK(w.second && w.first % word == 0 && w.second % word == 0 && w.first >= end);
        end = w.first + w.second;
        total += w.second;
    }
    CHECK(total == s.bytes);
}

void
verify_sweep(run_t &run, os_store_t *store, const std::string &pin, const sweep_t &s, bool child)
{
    run.enter(child ? "post" : "parent");
    os_info_t info;
    auto      txn = begin(store, OS_COMMIT, pin, info);
    hid_t     file{};
    auto      d = open(txn, file);
    CHECK(pin == info.pin && H5Dget_offset(d) == s.offset);
    auto space = valid(H5Dget_space(d));
    CHECK(H5Sget_simple_extent_npoints(space) == static_cast<hssize_t>(sweep_elements));
    CHECK(H5Sclose(space) >= 0);
    // Every element of the dataset is compared, so holes between the writes must still be original.
    std::vector<char> changed(sweep_elements, 0);
    if (child)
        for (const auto &w : s.plan())
            std::fill_n(changed.begin() + (s.start() + w.first / word), w.second / word, char(1));
    std::vector<int32_t> data(sweep_elements);
    slab_io(run, d, 0, sweep_elements, data, false);
    for (hsize_t i = 0; i < sweep_elements; ++i)
        CHECK(data[i] == (changed[i] ? -int32_t(i) - 1 : original(i)));
    CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
}

run_t
run_once(sweep_t *s = nullptr)
{
    if (s)
        check_plan(*s);
    char tmpl[] = "native-traffic-XXXXXX";
    CHECK(mkdtemp(tmpl));
    const auto dir = fs::absolute(tmpl);
    struct guard_t {
        fs::path d;
        ~guard_t()
        {
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } guard{dir};

    const auto                        offset = setup(dir, s ? sweep_elements : elements);
    std::vector<std::vector<int32_t>> payloads; // built before the timed transaction
    if (s) {
        s->offset  = offset;
        s->address = ((offset + k_extent_bytes - 1) / k_extent_bytes) * k_extent_bytes + s->shift;
        CHECK(offset % word == 0);
        for (const auto &w : s->plan()) {
            const hsize_t first = s->start() + w.first / word;
            CHECK(first + w.second / word <= sweep_elements);
            auto &p = payloads.emplace_back(w.second / word);
            for (size_t i = 0; i < p.size(); ++i)
                p[i] = -int32_t(first + i) - 1;
        }
    }
    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = true;
    run_t       run;
    os_store_t *store{};
    CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir) == OS_OK);

    os_info_t info;
    run.enter("pin");
    {
        auto t = begin(store, OS_BRANCH, "main", info);
        CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    }
    const std::string root = info.pin;
    if (!s)
        read_session(run, store, OS_COMMIT, root, "base", original);

    run.enter("update_begin");
    const auto started = s ? steady::now() : steady::time_point{};
    auto       txn     = begin(store, OS_UPDATE, "main", info);
    CHECK(root == info.pin);
    run.enter("update_open");
    hid_t file{};
    auto  d = open(txn, file);
    run.enter("update_write");
    if (s) {
        CHECK(H5Dget_offset(d) == offset);
        const auto writes = s->plan();
        for (size_t i = 0; i < writes.size(); ++i)
            slab_io(run, d, s->start() + writes[i].first / word, payloads[i].size(), payloads[i], true);
    }
    else {
        for (const auto &e : edits) {
            std::vector<int32_t> v(e[1]);
            for (size_t i = 0; i < v.size(); ++i)
                v[i] = updated(e[0] + i);
            slab_io(run, d, e[0], e[1], v, true);
        }
    }
    // Close never publishes. The close phase holds the driver's closing flush and truncate.
    run.enter("update_close");
    CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    run.enter("update_decide");
    CHECK(os_decide(txn, 1) == OS_OK);
    run.enter("update_publish");
    CHECK(os_publish(txn) == OS_OK);
    run.enter("update_release");
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
    const std::string child = info.attempted;
    CHECK(child.size() == 64 && child != root && os_free(&txn) == OS_OK);

    if (s) {
        s->transaction_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(steady::now() - started).count();
        verify_sweep(run, store, child, *s, true);
        verify_sweep(run, store, root, *s, false);
    }
    else {
        read_session(run, store, OS_COMMIT, child, "new", updated);
        read_session(run, store, OS_COMMIT, root, "old", original);
    }
    run.enter("end");
    // Reopen by branch name as well: the ref now names the child.
    {
        auto t = begin(store, OS_BRANCH, "main", info);
        CHECK(child == info.pin && os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    }
    run.stop();
    CHECK(os_store_free(&store) == OS_OK);
    aggregate(run);
    if (s) {
        // The entire fixture fits under one level-one node. Inspect the published root
        // outside the trace rather than inferring promotion from the requested alignment.
        auto local  = local_store_t::open({dir / "lineage", dir / "external", false}).value();
        auto commit = read_commit(*local, child).value();
        CHECK(commit.height == 2 && commit.page_log2 == k_extent_page_log2);
        auto node =
            read_node_with_extents(*local, format_hex64(commit.root_node_id), commit.page_log2).value();
        for (const auto &slot : node.slots)
            s->extents += slot.kind == slot_kind_t::native_extent;
    }
    else
        validate(run);
    return run;
}

// ---- M7.9a.4: repeated trials and per-phase statistics -------------------------------------
constexpr unsigned max_measured = 1000, max_warmup = 100;

struct trials_args_t {
    unsigned measured{}, warmup{};
};

unsigned
parse_count(const std::string &text, unsigned lo, unsigned hi, const char *what)
{
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument(std::string(what) + " must be a decimal integer");
    const unsigned v = unsigned(std::stoul(text));
    if (v < lo || v > hi)
        throw std::invalid_argument(std::string(what) + " must be in [" + std::to_string(lo) + ", " +
                                    std::to_string(hi) + "]");
    return v;
}

// Arguments after the mode word: --measured N --warmup W, both required, each once, any order.
trials_args_t
parse_trials(const std::vector<std::string> &args)
{
    trials_args_t out;
    bool          have_m = false, have_w = false;
    for (size_t i = 0; i < args.size(); i += 2) {
        if (i + 1 >= args.size())
            throw std::invalid_argument("missing value after " + args[i]);
        if (args[i] == "--measured" && !have_m) {
            out.measured = parse_count(args[i + 1], 1, max_measured, "--measured");
            have_m       = true;
        }
        else if (args[i] == "--warmup" && !have_w) {
            out.warmup = parse_count(args[i + 1], 0, max_warmup, "--warmup");
            have_w     = true;
        }
        else
            throw std::invalid_argument("unknown or repeated option " + args[i]);
    }
    if (!have_m || !have_w)
        throw std::invalid_argument("trials needs --measured N and --warmup W");
    return out;
}

sweep_t
parse_sweep(const std::vector<std::string> &args)
{
    if (args.size() != 2 || (args[1] != "aligned" && args[1] != "shifted"))
        throw std::invalid_argument("sweep needs BYTES aligned|shifted");
    const auto bytes = parse_count(args[0], 4, 4194304, "BYTES");
    if (!std::binary_search(std::begin(sweep_sizes), std::end(sweep_sizes), bytes))
        throw std::invalid_argument("unsupported sweep size");
    return {bytes, args[1] == "aligned" ? 0u : 4u};
}

// Calls and bytes of the store requests whose name starts with `prefix`, over phases starting with `scope`.
void
append_traffic(std::ostream &out, const run_t &run, const std::string &scope, const std::string &prefix)
{
    uint64_t calls = 0, bytes = 0;
    for (const auto &phase : run.phases)
        if (phase.starts_with(scope)) {
            calls += run.sum_any(store, phase, prefix);
            bytes += run.sum_prefix(store, phase, prefix);
        }
    out << ',' << calls << ',' << bytes;
}

// New immutable bytes. Every store write must belong to the update.
uint64_t
created_bytes(const run_t &run)
{
    uint64_t created = 0;
    for (const auto &[key, c] : run.cells) {
        const auto &[index, kind, name] = key;
        if (kind == store && name.starts_with("put_")) {
            CHECK(run.phases[index].starts_with("update_"));
            created += c.stored;
        }
    }
    return created;
}

std::string
sweep_csv(sweep_t s)
{
    const char       *map    = std::getenv("OBJSTORE_TEST_MAP");
    const std::string policy = map ? map : "fixed";
    if (policy != "fixed" && policy != "hybrid")
        throw std::invalid_argument("OBJSTORE_TEST_MAP must be fixed or hybrid");
    const auto run   = run_once(&s);
    const auto first = s.address >> k_extent_page_log2;
    const auto last  = (s.address + s.bytes - 1) >> k_extent_page_log2;
    CHECK(run.sum(logical, "update_write", "H5Dwrite") == s.bytes);
    CHECK(run.sum(logical, "update_write", "H5Dwrite", false) == 1);
    CHECK(policy == "hybrid" || !s.extents);
    const uint64_t created = created_bytes(run);
    CHECK(run.total(store, "put_immutable_pack") && run.total(store, "put_immutable_node"));
    CHECK(run.total(store, "put_immutable_commit") == 1 && run.total(store, "put_ref") == 1);
    std::ostringstream out;
    out << "policy,alignment,dataset_offset,start_element,file_address,first_page,last_page,pages,logical_"
           "bytes,"
           "update_get_calls,update_get_bytes,update_put_calls,update_put_bytes,update_stat_calls,update_"
           "stat_bytes,"
           "created_immutable_bytes,pack_calls,pack_bytes,node_calls,node_bytes,commit_calls,commit_bytes,"
           "ref_calls,ref_bytes,native_extents,post_logical_bytes,post_get_calls,post_get_bytes,post_stat_"
           "calls,"
           "post_stat_bytes,transaction_ns\n";
    out << policy << ',' << (s.shift ? "shifted" : "aligned") << ',' << s.offset << ',' << s.start() << ','
        << s.address << ',' << first << ',' << last << ',' << last - first + 1 << ',' << s.bytes;
    auto traffic = [&](const std::string &scope, const std::string &prefix) {
        append_traffic(out, run, scope, prefix);
    };
    for (const auto *op : {"get_", "put_", "stat_"})
        traffic("update_", op);
    out << ',' << created;
    for (const auto *op : {"put_immutable_pack", "put_immutable_node", "put_immutable_commit", "put_ref"})
        traffic("update_", op);
    out << ',' << s.extents << ',' << run.sum(logical, "post", "H5Dread");
    traffic("post", "get_");
    traffic("post", "stat_");
    out << ',' << s.transaction_ns << '\n';
    return out.str();
}

// ---- M7.9b.2: locality of 64 KiB of logical writes in one transaction ----------------------
constexpr unsigned locality_bytes = 65536;

struct locality_case_t {
    std::string  name;
    write_list_t writes;
};

// Every case writes locality_bytes in total, from the first extent boundary, in ascending order.
const std::vector<locality_case_t> &
locality_cases()
{
    static const auto cases = [] {
        auto make = [](const char *name, unsigned count, unsigned size, auto at) {
            locality_case_t c{name, {}};
            for (unsigned i = 0; i < count; ++i)
                c.writes.emplace_back(at(i), size);
            return c;
        };
        std::vector<locality_case_t> v;
        v.push_back(make("single_64k", 1, 65536, [](uint64_t) { return uint64_t{0}; }));
        v.push_back(make("adjacent_4k_x16", 16, 4096, [](uint64_t i) { return i * 4096; }));
        // 16 KiB stride: 61 pages from first to last, all inside one 256 KiB-aligned run of one extent.
        v.push_back(make("strided_4k_x16", 16, 4096, [](uint64_t i) { return i * 16384; }));
        // Four regions 256 KiB apart, four adjacent 4 KiB writes in each.
        v.push_back(
            make("regions_4k_x16", 16, 4096, [](uint64_t i) { return (i / 4) * 262144 + (i % 4) * 4096; }));
        v.push_back(make("adjacent_256b_x256", 256, 256, [](uint64_t i) { return i * 256; }));
        v.push_back(make("page_strided_256b_x256", 256, 256, [](uint64_t i) { return i * 4096; }));
        // 256 KiB stride across four 1 MiB regions (four 4 KiB writes per extent).
        v.push_back(make("spread_4k_x16", 16, 4096, [](uint64_t i) { return i * 262144; }));
        return v;
    }();
    return cases;
}

const locality_case_t &
find_locality(const std::string &name)
{
    for (const auto &c : locality_cases())
        if (c.name == name)
            return c;
    throw std::invalid_argument("unknown locality case " + name);
}

sweep_t
parse_locality(const std::vector<std::string> &args)
{
    if (args.size() != 1)
        throw std::invalid_argument("locality needs exactly one CASE");
    sweep_t s;
    s.bytes  = locality_bytes;
    s.writes = find_locality(args[0]).writes;
    return s;
}

std::string
locality_csv(const std::string &name)
{
    const char       *map    = std::getenv("OBJSTORE_TEST_MAP");
    const std::string policy = map ? map : "fixed";
    if (policy != "fixed" && policy != "hybrid")
        throw std::invalid_argument("OBJSTORE_TEST_MAP must be fixed or hybrid");
    auto       s    = parse_locality({name});
    const auto run  = run_once(&s);
    const auto plan = s.plan();
    // Geometry comes from the plan and the real file address, not from the traffic.
    std::set<uint64_t> pages, extent_ids;
    uint64_t           lo = std::numeric_limits<uint64_t>::max(), hi = 0;
    for (const auto &w : plan) {
        const auto begin = s.address + w.first, end = begin + w.second - 1;
        lo = std::min(lo, begin);
        hi = std::max(hi, end);
        for (auto p = begin >> k_extent_page_log2; p <= end >> k_extent_page_log2; ++p)
            pages.insert(p);
        for (auto e = begin / k_extent_bytes; e <= end / k_extent_bytes; ++e)
            extent_ids.insert(e);
    }
    const auto first = lo >> k_extent_page_log2, last = hi >> k_extent_page_log2;
    CHECK(run.sum(logical, "update_write", "H5Dwrite") == s.bytes);
    CHECK(run.sum(logical, "update_write", "H5Dwrite", false) == plan.size());
    CHECK(policy == "hybrid" || !s.extents);
    CHECK(s.extents <= extent_ids.size());
    const uint64_t created = created_bytes(run);
    CHECK(run.total(store, "put_immutable_pack") && run.total(store, "put_immutable_node"));
    CHECK(run.total(store, "put_immutable_commit") == 1 && run.total(store, "put_ref") == 1);
    std::ostringstream out;
    out << "policy,case,dataset_offset,start_element,file_address,logical_calls,logical_bytes,span_bytes,"
           "first_page,last_page,span_pages,unique_pages,touched_extents,native_extents,"
           "update_get_calls,update_get_bytes,update_put_calls,update_put_bytes,update_stat_calls,"
           "update_stat_bytes,created_immutable_bytes,pack_calls,pack_bytes,node_calls,node_bytes,"
           "commit_calls,commit_bytes,ref_calls,ref_bytes,post_logical_bytes,post_get_calls,"
           "post_get_bytes,post_stat_calls,post_stat_bytes,transaction_ns\n";
    out << policy << ',' << name << ',' << s.offset << ',' << s.start() << ',' << s.address << ','
        << run.sum(logical, "update_write", "H5Dwrite", false) << ','
        << run.sum(logical, "update_write", "H5Dwrite") << ',' << hi - lo + 1 << ',' << first << ',' << last
        << ',' << last - first + 1 << ',' << pages.size() << ',' << extent_ids.size() << ',' << s.extents;
    for (const auto *op : {"get_", "put_", "stat_"})
        append_traffic(out, run, "update_", op);
    out << ',' << created;
    for (const auto *op : {"put_immutable_pack", "put_immutable_node", "put_immutable_commit", "put_ref"})
        append_traffic(out, run, "update_", op);
    out << ',' << run.sum(logical, "post", "H5Dread");
    append_traffic(out, run, "post", "get_");
    append_traffic(out, run, "post", "stat_");
    out << ',' << s.transaction_ns << '\n';
    return out.str();
}

// ---- M7.9b.3: dataset size and mapping policy ------------------------------------------------
constexpr unsigned scaling_sizes[]     = {262144, 524288, 1048576, 4194304, 16777216, 33554432};
const char *const  scaling_workloads[] = {"tail_4k", "full_rewrite", "demote_4k"};
constexpr unsigned scaling_edit_bytes  = 4096;

int32_t
updated_1(hsize_t i)
{
    return -int32_t(i) - 1;
}

int32_t
updated_2(hsize_t i)
{
    return -int32_t(i) - 1000000;
}

struct scaling_t {
    unsigned    bytes{};
    std::string workload;
    hsize_t
    n() const
    {
        return bytes / word;
    }
};

scaling_t
parse_scaling(const std::vector<std::string> &args)
{
    if (args.size() != 2)
        throw std::invalid_argument("scaling needs BYTES tail_4k|full_rewrite|demote_4k");
    const auto bytes = parse_count(args[0], 1, 33554432, "BYTES");
    if (!std::binary_search(std::begin(scaling_sizes), std::end(scaling_sizes), bytes))
        throw std::invalid_argument("unsupported scaling size");
    if (std::find(std::begin(scaling_workloads), std::end(scaling_workloads), args[1]) ==
        std::end(scaling_workloads))
        throw std::invalid_argument("unknown scaling workload " + args[1]);
    return {bytes, args[1]};
}

std::string
map_policy()
{
    const char       *map    = std::getenv("OBJSTORE_TEST_MAP");
    const std::string policy = map ? map : "fixed";
    if (policy != "fixed" && policy != "hybrid")
        throw std::invalid_argument("OBJSTORE_TEST_MAP must be fixed or hybrid");
    return policy;
}

struct tree_t {
    unsigned height{};
    uint64_t tree_nodes{}, leaf_nodes{}, native_extents{};
};

void
walk_tree(object_store_t &store, const std::string &node_id, unsigned level, unsigned page_log2, tree_t &t,
          std::map<std::string, uint64_t> *sizes = nullptr)
{
    auto node = read_node_with_extents(store, node_id, uint8_t(page_log2)).value();
    CHECK(node.level == level);
    if (sizes && !sizes->contains(node_id)) {
        const auto size = store.stat_immutable(immutable_kind_t::node, node_id).value().size;
        CHECK(valid_node_size(size));
        sizes->emplace(node_id, size);
    }
    ++t.tree_nodes;
    if (level == 0) {
        ++t.leaf_nodes;
        for (const auto &slot : node.slots)
            CHECK(slot.kind == slot_kind_t::empty || slot.kind == slot_kind_t::page ||
                  slot.kind == slot_kind_t::external_page);
        return;
    }
    for (const auto &slot : node.slots) {
        if (slot.kind == slot_kind_t::native_extent) {
            CHECK(level == 1);
            ++t.native_extents;
        }
        else if (slot.kind == slot_kind_t::child)
            walk_tree(store, format_hex64(slot.object_id), level - 1, page_log2, t, sizes);
        else
            CHECK(slot.kind == slot_kind_t::empty ||
                  (slot.kind == slot_kind_t::external_extent && level == 1));
    }
}

tree_t
inspect_tree(object_store_t &store, const std::string &commit_id,
             std::map<std::string, uint64_t> *sizes = nullptr)
{
    const auto commit = read_commit(store, commit_id).value();
    CHECK(commit.page_log2 == k_extent_page_log2 && commit.height <= k_max_tree_height);
    tree_t t;
    t.height = commit.height;
    if (commit.height)
        walk_tree(store, format_hex64(commit.root_node_id), commit.height - 1u, commit.page_log2, t, sizes);
    return t;
}

struct scaling_run_t {
    scaling_t s;
    haddr_t   offset{}, address{};
    hsize_t   start{}, edit_elements{};
    uint64_t  transaction_ns{};
    tree_t    parent, child;
    run_t     run;
};

// Reads every element of the dataset in a pinned commit; `expect` gives the value of element i.
template <class F>
void
verify_scaling(run_t &run, os_store_t *store, const std::string &pin, const char *phase, haddr_t offset,
               hsize_t n, F expect)
{
    run.enter(phase);
    os_info_t info;
    auto      txn = begin(store, OS_COMMIT, pin, info);
    hid_t     file{};
    auto      d = open(txn, file);
    CHECK(pin == info.pin && H5Dget_offset(d) == offset);
    auto space = valid(H5Dget_space(d));
    CHECK(H5Sget_simple_extent_npoints(space) == static_cast<hssize_t>(n));
    CHECK(H5Sclose(space) >= 0);
    std::vector<int32_t> data(n);
    slab_io(run, d, 0, n, data, false);
    for (hsize_t i = 0; i < n; ++i)
        CHECK(data[i] == expect(i));
    CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
}

scaling_run_t
run_scaling(const scaling_t &s)
{
    const auto n      = s.n();
    char       tmpl[] = "native-traffic-XXXXXX";
    CHECK(mkdtemp(tmpl));
    const auto dir = fs::absolute(tmpl);
    struct guard_t {
        fs::path d;
        ~guard_t()
        {
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } guard{dir};

    scaling_run_t r;
    r.s               = s;
    const bool demote = s.workload == "demote_4k", tail = s.workload == "tail_4k";
    r.offset = setup(dir, n);
    CHECK(r.offset % word == 0);
    if (demote) {
        // Untraced: publish a full rewrite so that the traced parent holds only whole-dataset data.
        nt::trace()         = nt::trace_t{};
        nt::trace().enabled = false;
        os_store_t *store{};
        CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
        CHECK(objstore_test::bind_native(store, dir) == OS_OK);
        os_info_t info;
        auto      txn = begin(store, OS_UPDATE, "main", info);
        hid_t     file{};
        auto      d = open(txn, file);
        CHECK(H5Dget_offset(d) == r.offset);
        std::vector<int32_t> v(n);
        for (hsize_t i = 0; i < n; ++i)
            v[i] = updated_1(i);
        run_t scratch;
        nt::trace().phase = "setup";
        slab_io(scratch, d, 0, n, v, true);
        CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
        CHECK(os_decide(txn, 1) == OS_OK && os_publish(txn) == OS_OK);
        CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
        CHECK(os_free(&txn) == OS_OK && os_store_free(&store) == OS_OK);
    }

    r.edit_elements = tail ? scaling_edit_bytes / word : demote ? scaling_edit_bytes / word : n;
    if (tail) {
        r.start   = n - r.edit_elements;
        r.address = r.offset + s.bytes - scaling_edit_bytes;
    }
    else if (demote) {
        r.address = s.bytes >= 4 * k_extent_bytes
                        ? ((r.offset + k_extent_bytes - 1) / k_extent_bytes) * k_extent_bytes
                        : ((r.offset + 4096 - 1) / 4096) * 4096;
        r.start   = (r.address - r.offset) / word;
    }
    else {
        r.start   = 0;
        r.address = r.offset;
    }
    CHECK(r.start + r.edit_elements <= n && r.address == r.offset + r.start * word);
    std::vector<int32_t> payload(r.edit_elements); // built before the timed transaction
    for (hsize_t j = 0; j < r.edit_elements; ++j)
        payload[j] = demote ? updated_2(r.start + j) : updated_1(r.start + j);

    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = true;
    os_store_t *store{};
    CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir) == OS_OK);

    os_info_t info;
    r.run.enter("pin");
    {
        auto t = begin(store, OS_BRANCH, "main", info);
        CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    }
    const std::string root = info.pin;

    r.run.enter("update_begin");
    const auto started = steady::now();
    auto       txn     = begin(store, OS_UPDATE, "main", info);
    CHECK(root == info.pin);
    r.run.enter("update_open");
    hid_t file{};
    auto  d = open(txn, file);
    r.run.enter("update_write");
    CHECK(H5Dget_offset(d) == r.offset);
    slab_io(r.run, d, r.start, r.edit_elements, payload, true);
    r.run.enter("update_close");
    CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    r.run.enter("update_decide");
    CHECK(os_decide(txn, 1) == OS_OK);
    r.run.enter("update_publish");
    CHECK(os_publish(txn) == OS_OK);
    r.run.enter("update_release");
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
    const std::string child = info.attempted;
    CHECK(child.size() == 64 && child != root && os_free(&txn) == OS_OK);
    r.transaction_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(steady::now() - started).count();

    const hsize_t lo = r.start, hi = r.start + r.edit_elements;
    verify_scaling(r.run, store, child, "post", r.offset, n, [&](hsize_t i) {
        if (i >= lo && i < hi)
            return demote ? updated_2(i) : updated_1(i);
        return demote ? updated_1(i) : original(i);
    });
    verify_scaling(r.run, store, root, "parent", r.offset, n,
                   [&](hsize_t i) { return demote ? updated_1(i) : original(i); });
    r.run.enter("end");
    {
        auto t = begin(store, OS_BRANCH, "main", info);
        CHECK(child == info.pin && os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    }
    r.run.stop();
    CHECK(os_store_free(&store) == OS_OK);
    aggregate(r.run);

    auto local = local_store_t::open({dir / "lineage", dir / "external", false}).value();
    r.parent   = inspect_tree(*local, root);
    r.child    = inspect_tree(*local, child);
    return r;
}

std::string
scaling_csv(const scaling_t &s)
{
    const std::string policy = map_policy();
    const auto        r      = run_scaling(s);
    const auto       &run    = r.run;
    const uint64_t    wbytes = r.edit_elements * word;
    const auto        first  = r.address >> k_extent_page_log2;
    const auto        last   = (r.address + wbytes - 1) >> k_extent_page_log2;
    CHECK(run.sum(logical, "update_write", "H5Dwrite") == wbytes);
    CHECK(run.sum(logical, "update_write", "H5Dwrite", false) == 1);
    CHECK(run.sum(logical, "post", "H5Dread") == s.bytes);
    if (policy == "fixed")
        CHECK(r.parent.native_extents == 0 && r.child.native_extents == 0);
    if (s.workload != "demote_4k")
        CHECK(r.parent.height == 0 && r.parent.tree_nodes == 0 && r.parent.native_extents == 0);
    CHECK(r.child.height >= 1 && r.child.leaf_nodes <= r.child.tree_nodes);
    const uint64_t created = created_bytes(run);
    CHECK(run.total(store, "put_immutable_pack") && run.total(store, "put_immutable_node"));
    CHECK(run.total(store, "put_immutable_commit") == 1 && run.total(store, "put_ref") == 1);
    std::ostringstream out;
    out << "policy,dataset_bytes,workload,dataset_offset,start_element,file_address,logical_calls,logical_"
           "bytes,"
           "first_page,last_page,pages,parent_height,parent_tree_nodes,parent_native_extents,commit_height,"
           "tree_nodes,leaf_nodes,native_extents,update_get_calls,update_get_bytes,update_put_calls,"
           "update_put_bytes,update_stat_calls,update_stat_bytes,created_immutable_bytes,pack_calls,pack_"
           "bytes,"
           "node_calls,node_bytes,commit_calls,commit_bytes,ref_calls,ref_bytes,post_logical_bytes,"
           "post_get_calls,post_get_bytes,post_stat_calls,post_stat_bytes,transaction_ns\n";
    out << policy << ',' << s.bytes << ',' << s.workload << ',' << r.offset << ',' << r.start << ','
        << r.address << ',' << run.sum(logical, "update_write", "H5Dwrite", false) << ',' << wbytes << ','
        << first << ',' << last << ',' << last - first + 1 << ',' << r.parent.height << ','
        << r.parent.tree_nodes << ',' << r.parent.native_extents << ',' << r.child.height << ','
        << r.child.tree_nodes << ',' << r.child.leaf_nodes << ',' << r.child.native_extents;
    for (const auto *op : {"get_", "put_", "stat_"})
        append_traffic(out, run, "update_", op);
    out << ',' << created;
    uint64_t pack_calls = 0, node_calls = 0, commit_calls = 0, ref_calls = 0;
    for (const auto *op : {"put_immutable_pack", "put_immutable_node", "put_immutable_commit", "put_ref"}) {
        append_traffic(out, run, "update_", op);
    }
    pack_calls   = run.total(store, "put_immutable_pack");
    node_calls   = run.total(store, "put_immutable_node");
    commit_calls = run.total(store, "put_immutable_commit");
    ref_calls    = run.total(store, "put_ref");
    CHECK(pack_calls > 0 && node_calls > 0 && commit_calls == 1 && ref_calls == 1);
    out << ',' << run.sum(logical, "post", "H5Dread");
    append_traffic(out, run, "post", "get_");
    append_traffic(out, run, "post", "stat_");
    out << ',' << r.transaction_ns << '\n';
    return out.str();
}

// Everything but the last column, which is the only timing.
std::string
without_time(const std::string &csv_text)
{
    std::string        out;
    std::istringstream in(csv_text);
    for (std::string line; std::getline(in, line);)
        out += line.substr(0, line.rfind(',')) + '\n';
    return out;
}

struct stats_t {
    uint64_t count{}, min{}, median{}, p95{}, max{};
    bool     operator==(const stats_t &) const = default;
};

// median: middle sample, or for an even count the floor of the mean of the two middle samples.
// p95: nearest rank, the sample at 1-based rank ceil(0.95 * count) of the sorted samples.
stats_t
summarize(std::vector<uint64_t> v)
{
    if (v.empty())
        throw std::invalid_argument("no samples");
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    stats_t      s;
    s.count  = n;
    s.min    = v.front();
    s.max    = v.back();
    s.median = n % 2 ? v[n / 2] : v[n / 2 - 1] / 2 + v[n / 2] / 2 + ((v[n / 2 - 1] & v[n / 2]) & 1);
    s.p95    = v[(95 * n + 99) / 100 - 1];
    return s;
}

uint64_t
phase_ns(const run_t &run, const std::string &phase)
{
    auto it = run.elapsed.find(phase);
    return it == run.elapsed.end() ? 0 : uint64_t(it->second.count());
}

// Rows are in the phase order of the first run. Every run must have the same phases in that order.
std::string
stats_csv(const std::vector<run_t> &runs)
{
    if (runs.empty())
        throw std::invalid_argument("no runs");
    std::ostringstream out;
    out << "run,phase,samples,min_ns,median_ns,p95_ns,max_ns\n";
    for (const auto &r : runs)
        if (r.phases != runs[0].phases)
            throw std::runtime_error("phase lists differ between runs");
    for (const auto &phase : runs[0].phases) {
        std::vector<uint64_t> v;
        for (const auto &r : runs)
            v.push_back(phase_ns(r, phase));
        const auto s = summarize(v);
        out << "native_read_update," << phase << ',' << s.count << ',' << s.min << ',' << s.median << ','
            << s.p95 << ',' << s.max << '\n';
    }
    return out.str();
}

// Counts and bytes, never time. Empty string means equal, else the first difference.
std::string
accounting_diff(const run_t &a, const run_t &b)
{
    if (csv(a, false) != csv(b, false))
        return "csv accounting differs";
    if (amplification_csv(a) != amplification_csv(b))
        return "amplification accounting differs";
    return {};
}

template <class F>
bool
throws(F &&f)
{
    try {
        f();
    }
    catch (const std::exception &) {
        return true;
    }
    return false;
}

void
check_sweep()
{
    for (auto n : sweep_sizes)
        for (const auto *alignment : {"aligned", "shifted"})
            CHECK(parse_sweep({std::to_string(n), alignment}).bytes == n);
    CHECK(throws([] { parse_sweep({"8", "aligned"}); }));
    CHECK(throws([] { parse_sweep({"4194305", "aligned"}); }));
    CHECK(throws([] { parse_sweep({"4", "other"}); }));
    CHECK(throws([] { parse_sweep({"4", "aligned", "extra"}); }));
    for (const auto *alignment : {"aligned", "shifted"}) {
        const bool         aligned = !std::strcmp(alignment, "aligned");
        std::istringstream csv(sweep_csv(parse_sweep({"1048576", alignment})));
        std::string        header, row;
        CHECK(std::getline(csv, header) && std::getline(csv, row));
        CHECK(std::count(header.begin(), header.end(), ',') == 30);
        std::istringstream       fields(row);
        std::vector<std::string> v;
        for (std::string field; std::getline(fields, field, ',');)
            v.push_back(field);
        CHECK(v.size() == 31 && v[1] == alignment);
        auto n = [&](size_t i) { return std::stoull(v.at(i)); };
        CHECK(n(2) + n(3) * word == n(4) && n(4) == k_extent_bytes + (aligned ? 0 : 4));
        CHECK(n(5) == 256 && n(6) == (aligned ? 511 : 512) && n(7) == (aligned ? 256 : 257));
        CHECK(n(8) == k_extent_bytes && n(11) == n(16) + n(18) + n(20) + n(22));
        CHECK(n(12) == n(17) + n(19) + n(21) + n(23) && n(15) > 0 && n(15) <= n(12) - n(23));
        if (aligned)
            CHECK(n(24) == (v[0] == "hybrid" ? 1u : 0u));
        CHECK(n(25) == sweep_elements * word && n(26) && n(27) && n(30));
    }
}

void
check_locality()
{
    struct want_t {
        const char *name;
        size_t      calls;
        uint64_t    span_bytes, span_pages, unique_pages, touched_extents;
    };
    const want_t table[] = {
        {"single_64k", 1, 65536, 16, 16, 1},           {"adjacent_4k_x16", 16, 65536, 16, 16, 1},
        {"strided_4k_x16", 16, 249856, 61, 16, 1},     {"regions_4k_x16", 16, 802816, 196, 16, 1},
        {"adjacent_256b_x256", 256, 65536, 16, 16, 1}, {"page_strided_256b_x256", 256, 1044736, 256, 256, 1},
        {"spread_4k_x16", 16, 3936256, 961, 16, 4}};
    CHECK(locality_cases().size() == std::size(table));
    for (size_t i = 0; i < std::size(table); ++i) {
        const auto &c = locality_cases()[i];
        CHECK(c.name == table[i].name && c.writes.size() == table[i].calls);
        const auto s = parse_locality({c.name});
        CHECK(s.bytes == locality_bytes && s.writes == c.writes);
        check_plan(s);
        uint64_t           total = 0;
        std::set<uint64_t> pages, extents;
        for (const auto &w : c.writes) {
            total += w.second;
            for (auto p = w.first >> k_extent_page_log2; p <= (w.first + w.second - 1) >> k_extent_page_log2;
                 ++p)
                pages.insert(p);
            for (auto e = w.first / k_extent_bytes; e <= (w.first + w.second - 1) / k_extent_bytes; ++e)
                extents.insert(e);
        }
        const auto span = c.writes.back().first + c.writes.back().second - c.writes.front().first;
        CHECK(total == locality_bytes && span == table[i].span_bytes);
        CHECK(((span - 1) >> k_extent_page_log2) + 1 == table[i].span_pages &&
              pages.size() == table[i].unique_pages);
        CHECK(extents.size() == table[i].touched_extents);
        CHECK(c.writes.back().first + c.writes.back().second <= table[i].touched_extents * k_extent_bytes);
    }
    // Negative: arguments and plans that must be refused.
    CHECK(throws([] { parse_locality({}); }));
    CHECK(throws([] { parse_locality({"single_64k", "extra"}); }));
    CHECK(throws([] { parse_locality({"single"}); }));
    CHECK(throws([] { parse_locality({""}); }));
    CHECK(throws([] { parse_locality({"SINGLE_64K"}); }));
    auto bad = [](unsigned bytes, write_list_t w) {
        sweep_t s;
        s.bytes  = bytes;
        s.writes = std::move(w);
        return throws([&] { check_plan(s); });
    };
    CHECK(!bad(8, {{0, 4}, {4, 4}}));
    CHECK(bad(8, {{0, 4}, {2, 4}}));         // overlap and unaligned
    CHECK(bad(8, {{4, 4}, {0, 4}}));         // descending
    CHECK(bad(8, {{0, 4}, {4, 8}}));         // wrong total
    CHECK(bad(8, {{0, 4}, {4, 2}, {6, 2}})); // partial element
    CHECK(bad(4, {{0, 0}, {0, 4}}));         // empty write

    // Positive: single-extent spread, dense, and multi-extent spread cases, with exact write
    // geometry. A second run of each must match in everything but time.
    for (const size_t idx : {size_t{3}, size_t{5}, size_t{6}}) {
        const auto       &want = table[idx];
        const std::string a = locality_csv(want.name), b = locality_csv(want.name);
        CHECK(without_time(a) == without_time(b));
        std::istringstream in(a);
        std::string        header, row;
        CHECK(std::getline(in, header) && std::getline(in, row) && !std::getline(in, header));
        std::istringstream       hs(a.substr(0, a.find('\n')));
        std::vector<std::string> names, v;
        for (std::string f; std::getline(hs, f, ',');)
            names.push_back(f);
        std::istringstream fields(row);
        for (std::string f; std::getline(fields, f, ',');)
            v.push_back(f);
        CHECK(names.size() == 35 && v.size() == 35 && names[1] == "case" && v[1] == want.name);
        auto              n = [&](size_t i) { return std::stoull(v.at(i)); };
        const std::string policy =
            std::getenv("OBJSTORE_TEST_MAP") ? std::getenv("OBJSTORE_TEST_MAP") : "fixed";
        CHECK(v[0] == policy);
        CHECK(n(2) + n(3) * word == n(4) && n(4) == k_extent_bytes);
        CHECK(n(5) == want.calls && n(6) == locality_bytes && n(7) == want.span_bytes);
        CHECK(n(8) == 256u && n(9) == 256u + want.span_pages - 1 && n(10) == want.span_pages);
        CHECK(n(11) == want.unique_pages && n(12) == want.touched_extents);
        CHECK(n(13) <= (policy == "hybrid" ? n(12) : 0u));
        CHECK(n(16) == n(21) + n(23) + n(25) + n(27) && n(17) == n(22) + n(24) + n(26) + n(28));
        CHECK(n(25) == 1 && n(27) == 1 && n(28) == 80 && n(21) && n(23) && n(22) && n(24));
        CHECK(n(20) > 0 && n(20) <= n(17) - n(28) && n(29) == sweep_elements * word && n(30) && n(31) &&
              n(34));
    }
    CHECK(throws([] { locality_csv("nonsense"); }));
}

std::vector<std::string>
split_csv(const std::string &line)
{
    std::istringstream       in(line);
    std::vector<std::string> v;
    for (std::string f; std::getline(in, f, ',');)
        v.push_back(f);
    return v;
}

void
check_scaling()
{
    for (auto n : scaling_sizes)
        for (const auto *w : scaling_workloads) {
            const auto s = parse_scaling({std::to_string(n), w});
            CHECK(s.bytes == n && s.workload == w && n % 4096 == 0 && s.n() * word == n);
        }
    for (const auto *b : {"0", "4096", "1000000", "67108864", "", "-262144", "262144x"})
        CHECK(throws([&] { parse_scaling({b, "tail_4k"}); }));
    for (const auto *w : {"", "aligned", "TAIL_4K"})
        CHECK(throws([&] { parse_scaling({"262144", w}); }));
    CHECK(throws([] { parse_scaling({}); }));
    CHECK(throws([] { parse_scaling({"262144"}); }));
    CHECK(throws([] { parse_scaling({"262144", "tail_4k", "extra"}); }));
    // The three values of one element must differ for every element of the largest dataset.
    for (hsize_t i = 0; i < 33554432 / word; i += 4099)
        CHECK(original(i) != updated_1(i) && original(i) != updated_2(i) && updated_1(i) != updated_2(i));

    struct case_t {
        unsigned    bytes;
        const char *workload;
    };
    const std::string policy = map_policy();
    for (const auto &c : {case_t{262144, "tail_4k"}, case_t{262144, "full_rewrite"},
                          case_t{4194304, "full_rewrite"}, case_t{4194304, "demote_4k"}}) {
        const auto        s = parse_scaling({std::to_string(c.bytes), c.workload});
        const std::string a = scaling_csv(s), b = scaling_csv(s);
        CHECK(without_time(a) == without_time(b));
        std::istringstream rows(a);
        std::string        header, row, extra;
        CHECK(std::getline(rows, header) && std::getline(rows, row) && !std::getline(rows, extra));
        const auto names = split_csv(header), v = split_csv(row);
        CHECK(names.size() == 39 && v.size() == 39 && names[0] == "policy" && names[38] == "transaction_ns");
        CHECK(v[0] == policy && v[1] == std::to_string(c.bytes) && v[2] == c.workload);
        auto       n    = [&](size_t i) { return std::stoull(v.at(i)); };
        const bool full = !std::strcmp(c.workload, "full_rewrite");
        if (!std::strcmp(c.workload, "tail_4k")) {
            const uint64_t addr = n(3) + c.bytes - 4096, p0 = addr / 4096, p1 = (addr + 4095) / 4096;
            CHECK(n(5) == addr && n(4) == (addr - n(3)) / word && n(8) == p0 && n(9) == p1 &&
                  n(10) == p1 - p0 + 1);
        }
        CHECK(n(3) + n(4) * word == n(5) && n(6) == 1 && n(7) == (full ? c.bytes : 4096u));
        CHECK(n(10) == n(9) - n(8) + 1 && n(33) == c.bytes && n(34) && n(24) > 0);
        CHECK(n(14) >= 1 && n(15) >= n(16) && n(25) > 0 && n(27) > 0 && n(29) == 1 && n(31) == 1);
        CHECK(n(20) == n(25) + n(27) + n(29) + n(31) && n(21) == n(26) + n(28) + n(30) + n(32));
        if (policy == "fixed")
            CHECK(n(13) == 0 && n(17) == 0);
        if (c.bytes == 262144 && full)
            CHECK(n(14) == 1 && n(15) == 1 && n(16) == 1 && n(17) == 0);
        if (c.bytes == 4194304 && full) {
            CHECK(n(14) == 2);
            if (policy == "hybrid")
                CHECK(n(15) == 2 && n(16) == 1 && n(17) == 4);
        }
        if (c.bytes == 4194304 && !full) {
            CHECK(n(11) == 2);
            if (policy == "hybrid") {
                // The edit breaks both the superblock extent and the aligned data extent.
                CHECK(n(12) == 2 && n(13) == 4);
                CHECK(n(14) == 2 && n(15) == 4 && n(16) == 3 && n(17) == 2);
            }
        }
    }
}

// ---- M7.9b.4: HDF5 dataset layouts ------------------------------------------------------------
constexpr uint32_t layout_rows = 1024, layout_cols = 1024;
constexpr uint64_t layout_dataset_bytes = uint64_t(layout_rows) * layout_cols * word;

int32_t
layout_original(uint32_t r, uint32_t c)
{
    return int32_t(((r * 17 + c * 31) & 63) + 100);
}

int32_t
layout_wide(uint32_t r, uint32_t c)
{
    return -int32_t(((uint64_t(r) * 1024 + uint64_t(c)) * 65537ULL) & 0x7fffffffULL) - 1;
}

int32_t
layout_compact(uint32_t r, uint32_t c)
{
    return -int32_t(((r * 3 + c * 5) & 3) + 10);
}

struct layout_t {
    const char *name;
    hsize_t     chunk_rows, chunk_cols; // 0 means contiguous
    bool        scaleoffset;
    const char *
    filter() const
    {
        return scaleoffset ? "scaleoffset" : "none";
    }
    uint64_t
    chunk_bytes() const
    {
        return chunk_rows * chunk_cols * word;
    }
};

struct layout_workload_t {
    const char *name;
    uint32_t    row0, col0, rows, cols;
    bool        compact;
    uint64_t
    bytes() const
    {
        return uint64_t(rows) * cols * word;
    }
};

const layout_t          layouts[]          = {{"contiguous", 0, 0, false},   {"chunk_1k", 16, 16, false},
                                              {"chunk_4k", 32, 32, false},   {"chunk_64k", 128, 128, false},
                                              {"chunk_1m", 512, 512, false}, {"scaleoffset_64k", 128, 128, true}};
const layout_workload_t layout_workloads[] = {{"tile_64k", 256, 256, 128, 128, false},
                                              {"band_64k", 256, 0, 16, 1024, false},
                                              {"full_expand", 0, 0, 1024, 1024, false},
                                              {"full_compact", 0, 0, 1024, 1024, true}};

struct layout_args_t {
    layout_t          l;
    layout_workload_t w;
};

layout_args_t
parse_layout(const std::vector<std::string> &args)
{
    if (args.size() != 2)
        throw std::invalid_argument("layout needs LAYOUT WORKLOAD");
    for (const auto &l : layouts)
        if (args[0] == l.name)
            for (const auto &w : layout_workloads)
                if (args[1] == w.name)
                    return {l, w};
    for (const auto &l : layouts)
        if (args[0] == l.name)
            throw std::invalid_argument("unknown layout workload " + args[1]);
    throw std::invalid_argument("unknown layout " + args[0]);
}

int32_t
layout_expected(const layout_args_t &a, uint32_t r, uint32_t c, bool child)
{
    const auto &w = a.w;
    if (child && r >= w.row0 && r < w.row0 + w.rows && c >= w.col0 && c < w.col0 + w.cols)
        return w.compact ? layout_compact(r, c) : layout_wide(r, c);
    return layout_original(r, c);
}

void
slab_io_2d(run_t &run, hid_t d, uint32_t row0, uint32_t col0, uint32_t rows, uint32_t cols,
           std::vector<int32_t> &data, bool write)
{
    const hsize_t start[2] = {row0, col0}, count[2] = {rows, cols};
    h5_guard_t    space(valid(H5Dget_space(d)), H5Sclose);
    h5_guard_t    mem(valid(H5Screate_simple(2, count, nullptr)), H5Sclose);
    CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, start, nullptr, count, nullptr) >= 0);
    CHECK(data.size() == size_t(rows) * cols);
    if (write)
        CHECK(H5Dwrite(d, H5T_NATIVE_INT32, mem, space, H5P_DEFAULT, data.data()) >= 0);
    else
        CHECK(H5Dread(d, H5T_NATIVE_INT32, mem, space, H5P_DEFAULT, data.data()) >= 0);
    run.add(nt::trace().phase, logical, write ? "H5Dwrite" : "H5Dread", uint64_t(rows) * cols * word);
    mem.close();
    space.close();
}

uint64_t
setup_layout(const fs::path &dir, const layout_t &l, int32_t (*fill)(uint32_t, uint32_t) = layout_original)
{
    fs::create_directories(dir / "external");
    const auto base = dir / "external" / "base.h5";
    h5_guard_t p(valid(H5Pcreate(H5P_FILE_ACCESS)), H5Pclose);
    CHECK(H5Pset_fapl_sec2(p) >= 0);
    h5_guard_t f(valid(H5Fcreate(base.c_str(), H5F_ACC_EXCL, H5P_DEFAULT, p)), H5Fclose); // owned: sec2
    p.close();
    const hsize_t dims[2] = {layout_rows, layout_cols};
    h5_guard_t    space(valid(H5Screate_simple(2, dims, nullptr)), H5Sclose);
    h5_guard_t    dcpl(valid(H5Pcreate(H5P_DATASET_CREATE)), H5Pclose);
    // No wall-clock mtime in the object header, so bytes and traffic repeat across seconds.
    CHECK(H5Pset_obj_track_times(dcpl, false) >= 0);
    if (l.chunk_rows) {
        const hsize_t chunk[2] = {l.chunk_rows, l.chunk_cols};
        CHECK(H5Pset_chunk(dcpl, 2, chunk) >= 0);
    }
    if (l.scaleoffset) {
        CHECK(H5Zfilter_avail(H5Z_FILTER_SCALEOFFSET) > 0);
        CHECK(H5Pset_scaleoffset(dcpl, H5Z_SO_INT, H5Z_SO_INT_MINBITS_DEFAULT) >= 0);
    }
    h5_guard_t           d(valid(H5Dcreate2(f, "data", H5T_STD_I32LE, space, H5P_DEFAULT, dcpl, H5P_DEFAULT)),
                           H5Dclose);
    std::vector<int32_t> v(size_t(layout_rows) * layout_cols);
    for (uint32_t r = 0; r < layout_rows; ++r)
        for (uint32_t c = 0; c < layout_cols; ++c)
            v[size_t(r) * layout_cols + c] = fill(r, c);
    CHECK(H5Dwrite(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data()) >= 0);
    CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
    CHECK((H5Dget_offset(d) != HADDR_UNDEF) == (l.chunk_rows == 0));
    const uint64_t storage = H5Dget_storage_size(d);
    CHECK(storage > 0);
    d.close();
    dcpl.close();
    space.close();
    f.close();

    std::ifstream          in(base, std::ios::binary);
    std::vector<std::byte> bytes(fs::file_size(base));
    CHECK(!bytes.empty() && in.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    auto digest = sha256(bytes);
    CHECK(digest);
    auto lineage = local_store_t::open({dir / "lineage", dir / "external", true});
    CHECK(lineage);
    auto           journal = objstore_test::native_journal(dir);
    genesis_spec_t spec;
    spec.branch = "main";
    spec.base   = commit_base_binding_t{"base.h5", {}, bytes.size(), *digest};
    CHECK(create_genesis(**lineage, *journal, spec).status == publish_status_t::published);
    return storage;
}

// Cold read session on `pin`: open, one read, verify, close. A parent read also checks the storage size
// before reading; the child reads never ask for it, so their traffic is the read alone.
void
layout_read(run_t &run, os_store_t *store, const std::string &pin, const char *phase, const layout_args_t &a,
            bool child, uint32_t row0, uint32_t col0, uint32_t rows, uint32_t cols, uint64_t *want_storage)
{
    run.enter(phase);
    os_info_t   info;
    auto        txn = begin(store, OS_COMMIT, pin, info);
    txn_guard_t guard{txn};
    hid_t       file{};
    auto        d = open(txn, file);
    guard.d       = d;
    CHECK(pin == info.pin);
    if (want_storage)
        CHECK(H5Dget_storage_size(d) == *want_storage);
    std::vector<int32_t> data(size_t(rows) * cols);
    slab_io_2d(run, d, row0, col0, rows, cols, data, false);
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            CHECK(data[size_t(r) * cols + c] == layout_expected(a, row0 + r, col0 + c, child));
    guard.d = -1;
    CHECK(H5Dclose(d) >= 0);
    CHECK(os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK);
    CHECK(os_free(&txn) == OS_OK);
}

// Storage size in a session of its own: H5Dget_storage_size walks the chunk index, which would add
// traffic to, and warm the metadata cache of, a read probe.
uint64_t
layout_storage(run_t &run, os_store_t *store, const std::string &pin)
{
    run.enter("storage");
    os_info_t   info;
    auto        txn = begin(store, OS_COMMIT, pin, info);
    txn_guard_t guard{txn};
    hid_t       file{};
    auto        d = open(txn, file);
    guard.d       = d;
    CHECK(pin == info.pin);
    const uint64_t s = H5Dget_storage_size(d);
    CHECK(s > 0);
    guard.d = -1;
    CHECK(H5Dclose(d) >= 0);
    CHECK(os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK);
    CHECK(os_free(&txn) == OS_OK);
    return s;
}

struct layout_run_t {
    run_t    run;
    uint64_t base_storage{}, child_storage{}, parent_eof{}, commit_eof{};
    uint64_t transaction_ns{};
    tree_t   child;
};

layout_run_t
run_layout(const layout_args_t &a)
{
    char tmpl[] = "native-traffic-XXXXXX";
    CHECK(mkdtemp(tmpl));
    const auto dir = fs::absolute(tmpl);
    struct guard_t {
        fs::path d;
        ~guard_t()
        {
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } guard{dir};

    layout_run_t out;
    const auto  &l   = a.l;
    const auto  &w   = a.w;
    out.base_storage = setup_layout(dir, l);
    std::vector<int32_t> payload(size_t(w.rows) * w.cols); // built before the timed transaction
    for (uint32_t r = 0; r < w.rows; ++r)
        for (uint32_t c = 0; c < w.cols; ++c)
            payload[size_t(r) * w.cols + c] =
                w.compact ? layout_compact(w.row0 + r, w.col0 + c) : layout_wide(w.row0 + r, w.col0 + c);

    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = true;
    auto         &run   = out.run;
    os_store_t   *store{};
    store_guard_t store_guard{store};
    CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir) == OS_OK);

    os_info_t info;
    run.enter("pin");
    {
        auto        t = begin(store, OS_BRANCH, "main", info);
        txn_guard_t tg{t};
        CHECK(os_abort(t) == OS_OK);
        CHECK(os_free(&t) == OS_OK);
    }
    const std::string root = info.pin;

    run.enter("update_begin");
    const auto  started = steady::now();
    auto        txn     = begin(store, OS_UPDATE, "main", info);
    txn_guard_t update_guard{txn};
    CHECK(root == info.pin);
    run.enter("update_open");
    hid_t file{};
    auto  d        = open(txn, file);
    update_guard.d = d;
    run.enter("update_write");
    CHECK((H5Dget_offset(d) != HADDR_UNDEF) == (l.chunk_rows == 0));
    slab_io_2d(run, d, w.row0, w.col0, w.rows, w.cols, payload, true);
    run.enter("update_close");
    update_guard.d = -1;
    CHECK(H5Dclose(d) >= 0);
    CHECK(os_close(txn) == OS_OK);
    run.enter("update_decide");
    CHECK(os_decide(txn, 1) == OS_OK);
    run.enter("update_publish");
    CHECK(os_publish(txn) == OS_OK);
    run.enter("update_release");
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
    const std::string child = info.attempted;
    CHECK(child.size() == 64 && child != root);
    CHECK(os_free(&txn) == OS_OK);
    out.transaction_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(steady::now() - started).count();

    layout_read(run, store, child, "tile", a, true, 256, 256, 128, 128, nullptr);
    layout_read(run, store, child, "post", a, true, 0, 0, layout_rows, layout_cols, nullptr);
    out.child_storage = layout_storage(run, store, child);
    layout_read(run, store, root, "parent", a, false, 0, 0, layout_rows, layout_cols, &out.base_storage);
    run.enter("end");
    {
        auto        t = begin(store, OS_BRANCH, "main", info);
        txn_guard_t tg{t};
        CHECK(child == info.pin);
        CHECK(os_abort(t) == OS_OK);
        CHECK(os_free(&t) == OS_OK);
    }
    run.stop();
    CHECK(os_store_free(&store) == OS_OK);
    aggregate(run);

    auto local     = local_store_t::open({dir / "lineage", dir / "external", false}).value();
    out.parent_eof = read_commit(*local, root).value().eof;
    out.commit_eof = read_commit(*local, child).value().eof;
    out.child      = inspect_tree(*local, child);
    CHECK(inspect_tree(*local, root).height == 0);
    return out;
}

std::string
layout_csv(const layout_args_t &a)
{
    const std::string policy = map_policy();
    const auto        r      = run_layout(a);
    const auto       &run    = r.run;
    const auto       &l      = a.l;
    const auto       &w      = a.w;
    uint64_t          draw_r = 0, meta_r = 0, draw_w = 0, meta_w = 0;
    for (const auto &phase : run.phases)
        if (phase.starts_with("update_")) {
            const auto dr = run.sum(vfd, phase, "read_DRAW"), dw = run.sum(vfd, phase, "write_DRAW");
            draw_r += dr;
            meta_r += run.sum_prefix(vfd, phase, "read_") - dr;
            draw_w += dw;
            meta_w += run.sum_prefix(vfd, phase, "write_") - dw;
        }
    const uint64_t logical_calls = run.sum(logical, "update_write", "H5Dwrite", false);
    const uint64_t logical_bytes = run.sum(logical, "update_write", "H5Dwrite");
    const uint64_t tile_logical  = run.sum(logical, "tile", "H5Dread");
    const uint64_t post_logical  = run.sum(logical, "post", "H5Dread");
    const uint64_t created       = created_bytes(run);
    auto           traffic_sum   = [&](const std::string &scope, const std::string &prefix) {
        uint64_t calls = 0, bytes = 0;
        for (const auto &phase : run.phases)
            if (phase.starts_with(scope)) {
                calls += run.sum_any(store, phase, prefix);
                bytes += run.sum_prefix(store, phase, prefix);
            }
        return std::pair{calls, bytes};
    };
    const auto pack     = traffic_sum("update_", "put_immutable_pack");
    const auto node     = traffic_sum("update_", "put_immutable_node");
    const auto commit   = traffic_sum("update_", "put_immutable_commit");
    const auto ref      = traffic_sum("update_", "put_ref");
    const auto post_get = traffic_sum("post", "get_");
    const auto tile_get = traffic_sum("tile", "get_");

    CHECK(logical_calls == 1 && logical_bytes == w.bytes());
    CHECK(tile_logical == 65536 && post_logical == layout_dataset_bytes);
    if (!l.scaleoffset) {
        CHECK(r.base_storage == layout_dataset_bytes && r.child_storage == layout_dataset_bytes);
        CHECK(draw_w >= logical_bytes);
    }
    else {
        CHECK(r.base_storage > 0 && r.base_storage < layout_dataset_bytes);
        if (std::string(w.name) == "full_compact")
            CHECK(r.child_storage > 0 && r.child_storage < r.base_storage);
        else
            CHECK(r.child_storage > r.base_storage);
    }
    CHECK(r.parent_eof > r.base_storage && r.commit_eof > r.child_storage);
    CHECK(policy == "hybrid" || r.child.native_extents == 0);
    CHECK(pack.first >= 1 && node.first >= 1 && commit.first == 1 && ref.first == 1 && created > 0);
    CHECK(post_get.second >= r.child_storage && tile_get.second > 0);

    std::ostringstream out;
    out << "policy,layout,workload,filter,dataset_bytes,chunk_rows,chunk_cols,chunk_bytes,logical_calls,"
           "logical_bytes,base_storage_bytes,child_storage_bytes,parent_eof,commit_eof,commit_height,"
           "tree_nodes,leaf_nodes,native_extents,update_vfd_draw_read_bytes,update_vfd_meta_read_bytes,"
           "update_vfd_draw_write_bytes,update_vfd_meta_write_bytes,update_get_calls,update_get_bytes,"
           "update_put_calls,update_put_bytes,update_stat_calls,update_stat_bytes,created_immutable_bytes,"
           "pack_calls,pack_bytes,node_calls,node_bytes,commit_calls,commit_bytes,ref_calls,ref_bytes,"
           "tile_logical_bytes,tile_get_calls,tile_get_bytes,tile_stat_calls,tile_stat_bytes,"
           "post_logical_bytes,post_get_calls,post_get_bytes,post_stat_calls,post_stat_bytes,transaction_"
           "ns\n";
    out << policy << ',' << l.name << ',' << w.name << ',' << l.filter() << ',' << layout_dataset_bytes << ','
        << l.chunk_rows << ',' << l.chunk_cols << ',' << l.chunk_bytes() << ',' << logical_calls << ','
        << logical_bytes << ',' << r.base_storage << ',' << r.child_storage << ',' << r.parent_eof << ','
        << r.commit_eof << ',' << r.child.height << ',' << r.child.tree_nodes << ',' << r.child.leaf_nodes
        << ',' << r.child.native_extents << ',' << draw_r << ',' << meta_r << ',' << draw_w << ',' << meta_w;
    for (const auto *op : {"get_", "put_", "stat_"})
        append_traffic(out, run, "update_", op);
    out << ',' << created;
    for (const auto *op : {"put_immutable_pack", "put_immutable_node", "put_immutable_commit", "put_ref"})
        append_traffic(out, run, "update_", op);
    out << ',' << tile_logical;
    append_traffic(out, run, "tile", "get_");
    append_traffic(out, run, "tile", "stat_");
    out << ',' << post_logical;
    append_traffic(out, run, "post", "get_");
    append_traffic(out, run, "post", "stat_");
    out << ',' << r.transaction_ns << '\n';
    return out.str();
}

std::vector<std::string>
layout_row(const std::string &csv_text, size_t cols)
{
    std::istringstream in(csv_text);
    std::string        header, row, extra;
    CHECK(std::getline(in, header) && std::getline(in, row) && !std::getline(in, extra));
    CHECK(split_csv(header).size() == cols && split_csv(header)[0] == "policy");
    CHECK(split_csv(header)[cols - 1] == "transaction_ns");
    auto v = split_csv(row);
    CHECK(v.size() == cols);
    return v;
}

void
check_layout()
{
    size_t pairs = 0;
    for (const auto &l : layouts)
        for (const auto &w : layout_workloads) {
            const auto p = parse_layout({l.name, w.name});
            CHECK(std::string(p.l.name) == l.name && std::string(p.w.name) == w.name);
            ++pairs;
        }
    CHECK(pairs == 24);
    CHECK(throws([] { parse_layout({}); }));
    CHECK(throws([] { parse_layout({"contiguous"}); }));
    CHECK(throws([] { parse_layout({"contiguous", "tile_64k", "extra"}); }));
    for (const auto *b : {"", "chunk_8k", "deflate_64k", "CONTIGUOUS"})
        CHECK(throws([&] { parse_layout({b, "tile_64k"}); }));
    for (const auto *b : {"", "tail_4k", "TILE_64K"})
        CHECK(throws([&] { parse_layout({"contiguous", b}); }));
    for (uint32_t r = 0; r < layout_rows; ++r)
        for (uint32_t c = 0; c < layout_cols; ++c) {
            const auto o = layout_original(r, c), wd = layout_wide(r, c), cp = layout_compact(r, c);
            CHECK(o != wd && o != cp && wd != cp);
        }

    struct case_t {
        const char *layout, *workload;
    };
    const std::string                               policy = map_policy();
    std::map<std::string, std::vector<std::string>> rows;
    for (const auto &c : {case_t{"contiguous", "tile_64k"}, case_t{"chunk_64k", "tile_64k"},
                          case_t{"scaleoffset_64k", "band_64k"}, case_t{"scaleoffset_64k", "full_compact"}}) {
        const auto        args = parse_layout({c.layout, c.workload});
        const std::string x = layout_csv(args), y = layout_csv(args);
        CHECK(without_time(x) == without_time(y));
        const auto v = layout_row(x, 48);
        CHECK(v[0] == policy && v[1] == c.layout && v[2] == c.workload);
        auto       n  = [&](size_t i) { return std::stoull(v.at(i)); };
        const bool so = c.layout == std::string_view("scaleoffset_64k");
        CHECK(v[3] == (so ? "scaleoffset" : "none") && n(4) == layout_dataset_bytes);
        CHECK(n(8) == 1 && n(9) == args.w.bytes() && n(37) == 65536 && n(42) == layout_dataset_bytes);
        // The tile and compact byte comparisons below are regression checks pinned to this fixture.
        CHECK(n(7) == args.l.chunk_bytes() && n(5) == args.l.chunk_rows && n(6) == args.l.chunk_cols);
        if (!so)
            CHECK(n(10) == layout_dataset_bytes && n(11) == layout_dataset_bytes && n(20) >= n(9));
        else if (std::string(c.workload) == "full_compact")
            CHECK(n(10) > 0 && n(10) < layout_dataset_bytes && n(11) > 0 && n(11) < n(10) &&
                  n(44) < layout_dataset_bytes);
        else
            CHECK(n(11) > n(10) && n(13) > n(12));
        CHECK(n(12) > n(10) && n(13) > n(11) && (policy == "hybrid" || n(17) == 0));
        CHECK(n(29) >= 1 && n(31) >= 1 && n(33) == 1 && n(35) == 1 && n(28) > 0);
        CHECK(n(44) >= n(11) && n(39) > 0 && n(47) > 0);
        rows[std::string(c.layout) + "/" + c.workload] = v;
    }
    const auto &flat = rows.at("contiguous/tile_64k"), &chunked = rows.at("chunk_64k/tile_64k");
    CHECK(std::stoull(chunked[25]) < std::stoull(flat[25]));
    CHECK(std::stoull(chunked[39]) < std::stoull(flat[39]));
}

// ---- M7.9b.5: native read patterns and cache effects ------------------------------------------
struct slab_t {
    uint32_t row0, col0, rows, cols;
    uint64_t
    bytes() const
    {
        return uint64_t(rows) * cols * word;
    }
};

const char *const reads_layout_names[]  = {"contiguous", "chunk_64k", "scaleoffset_64k"};
const char *const reads_cache_names[]   = {"default", "raw_off"};
const char *const reads_pattern_names[] = {"seq_full", "hot_tile", "strided_col", "random_4k"};

struct reads_args_t {
    layout_t    l;
    std::string cache, pattern;
    bool
    raw_off() const
    {
        return cache == "raw_off";
    }
};

template <size_t N>
bool
one_of(const std::string &v, const char *const (&names)[N])
{
    return std::find(std::begin(names), std::end(names), v) != std::end(names);
}

reads_args_t
parse_reads(const std::vector<std::string> &args)
{
    if (args.size() != 3)
        throw std::invalid_argument("reads needs LAYOUT default|raw_off PATTERN");
    if (!one_of(args[0], reads_layout_names))
        throw std::invalid_argument("unknown reads layout " + args[0]);
    if (!one_of(args[1], reads_cache_names))
        throw std::invalid_argument("unknown reads cache " + args[1]);
    if (!one_of(args[2], reads_pattern_names))
        throw std::invalid_argument("unknown reads pattern " + args[2]);
    for (const auto &l : layouts)
        if (args[0] == l.name)
            return {l, args[1], args[2]};
    throw std::invalid_argument("unknown reads layout " + args[0]);
}

std::vector<slab_t>
reads_plan(const std::string &pattern)
{
    std::vector<slab_t> plan;
    if (pattern == "seq_full")
        for (uint32_t k = 0; k < 16; ++k)
            plan.push_back({k * 64, 0, 64, 1024});
    else if (pattern == "hot_tile")
        for (uint32_t k = 0; k < 16; ++k) {
            const uint32_t q = k % 4;
            plan.push_back({256 + (q / 2) * 64, 256 + (q % 2) * 64, 64, 64});
        }
    else if (pattern == "strided_col")
        for (uint32_t k = 0; k < 16; ++k)
            plan.push_back({256, k * 64, 128, 8});
    else if (pattern == "random_4k")
        for (uint32_t k = 0; k < 32; ++k) {
            const uint32_t c_idx = (k * 19 + 7) % 64, sub = (k * 3) % 16;
            plan.push_back({(c_idx / 8) * 128 + (sub / 4) * 32, (c_idx % 8) * 128 + (sub % 4) * 32, 32, 32});
        }
    else
        throw std::invalid_argument("unknown reads pattern " + pattern);
    return plan;
}

uint64_t
reads_bytes(const std::vector<slab_t> &plan)
{
    uint64_t total = 0;
    for (const auto &s : plan)
        total += s.bytes();
    return total;
}

using buffers_t = std::vector<std::vector<int32_t>>;

// The dataset is opened through the requested cache mode. default keeps HDF5's default FAPL and DAPL.
// raw_off sets the sieve buffer size to 0 and the chunk cache to 0 slots and 0 bytes, and leaves the
// driver and the engine alone. objstore_vfd reports *flags = 0, so H5FD_FEAT_DATA_SIEVE is not
// advertised and HDF5 never sieves contiguous raw data in either mode: contiguous is a control, and
// only chunked and filtered layouts see the 1 MiB rdcc chunk cache go away. The file id is borrowed
// from the transaction.
hid_t
open_reads(os_txn_t *t, bool raw_off, hid_t &file)
{
    h5_guard_t fapl(valid(H5Pcreate(H5P_FILE_ACCESS)), H5Pclose);
    CHECK(H5Pset_fapl_objstore(fapl, t) >= 0);
    if (raw_off) {
        CHECK(H5Pset_sieve_buf_size(fapl, 0) >= 0);
        size_t size = 1;
        CHECK(H5Pget_sieve_buf_size(fapl, &size) >= 0 && size == 0);
    }
    CHECK(os_open(t, fapl, &file) == OS_OK);
    fapl.close();
    if (!raw_off)
        return valid(H5Dopen2(file, "data", H5P_DEFAULT));
    h5_guard_t dapl(valid(H5Pcreate(H5P_DATASET_ACCESS)), H5Pclose);
    CHECK(H5Pset_chunk_cache(dapl, 0, 0, 0.0) >= 0);
    size_t slots = 1, nbytes = 1;
    double w0 = 1.0;
    CHECK(H5Pget_chunk_cache(dapl, &slots, &nbytes, &w0) >= 0);
    CHECK(slots == 0 && nbytes == 0 && w0 == 0.0);
    return valid(H5Dopen2(file, "data", dapl));
}

void
read_plan(run_t &run, hid_t d, const std::vector<slab_t> &plan, buffers_t &buffers)
{
    for (size_t i = 0; i < plan.size(); ++i)
        slab_io_2d(run, d, plan[i].row0, plan[i].col0, plan[i].rows, plan[i].cols, buffers[i], false);
}

void
verify_reads(const std::vector<slab_t> &plan, const buffers_t &buffers)
{
    for (size_t i = 0; i < plan.size(); ++i)
        for (uint32_t r = 0; r < plan[i].rows; ++r)
            for (uint32_t c = 0; c < plan[i].cols; ++c)
                CHECK(buffers[i][size_t(r) * plan[i].cols + c] ==
                      layout_original(plan[i].row0 + r, plan[i].col0 + c));
}

void
clear_reads(buffers_t &buffers)
{
    for (auto &b : buffers)
        std::fill(b.begin(), b.end(), 0);
}

struct reads_run_t {
    run_t               run;
    std::vector<slab_t> plan;
    uint64_t            storage{}, commit_eof{}, cold_ns{}, warm_ns{}, reopen_ns{};
    tree_t              tree;
};

uint64_t
ns_since(steady::time_point t)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(steady::now() - t).count();
}

reads_run_t
run_reads(const reads_args_t &a)
{
    // The trace is global. Start clean and never leave it enabled for a later caller.
    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = false;
    struct trace_off_t {
        ~trace_off_t()
        {
            nt::trace().enabled = false;
        }
    } trace_off;

    char tmpl[] = "native-traffic-XXXXXX";
    CHECK(mkdtemp(tmpl));
    struct guard_t {
        fs::path d;
        bool     keep{false}; // an unreleased transaction may own a live journal in d
        ~guard_t()
        {
            if (keep)
                return;
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } guard{[&] {
        std::error_code ec;
        auto            abs = fs::absolute(tmpl, ec);
        return ec ? fs::path(tmpl) : abs;
    }()};
    const auto &dir = guard.d;

    reads_run_t out;
    out.plan = reads_plan(a.pattern);
    setup_layout(dir, a.l, layout_compact);

    // Untraced: publish the whole dataset as one child, then ask its storage size in a session of
    // its own so that the traced sessions never see that metadata walk.
    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = false;
    std::string child;
    {
        os_store_t   *store{};
        store_guard_t store_guard{store, &guard.keep};
        CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
        CHECK(objstore_test::bind_native(store, dir) == OS_OK);
        os_info_t info;
        {
            auto        txn = begin(store, OS_UPDATE, "main", info);
            txn_guard_t tg{txn, -1, &guard.keep};
            hid_t       file{};
            auto        d = open(txn, file);
            tg.d          = d;
            std::vector<int32_t> v(size_t(layout_rows) * layout_cols);
            for (uint32_t r = 0; r < layout_rows; ++r)
                for (uint32_t c = 0; c < layout_cols; ++c)
                    v[size_t(r) * layout_cols + c] = layout_original(r, c);
            CHECK(H5Dwrite(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data()) >= 0);
            tg.d = -1;
            CHECK(H5Dclose(d) >= 0);
            CHECK(os_close(txn) == OS_OK);
            CHECK(os_decide(txn, 1) == OS_OK);
            CHECK(os_publish(txn) == OS_OK);
            CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
            child = info.attempted;
            CHECK(child.size() == 64);
            CHECK(os_free(&txn) == OS_OK);
        }
        {
            auto        txn = begin(store, OS_COMMIT, child, info);
            txn_guard_t tg{txn, -1, &guard.keep};
            hid_t       file{};
            auto        d = open(txn, file);
            tg.d          = d;
            out.storage   = H5Dget_storage_size(d);
            CHECK(out.storage > 0);
            tg.d = -1;
            CHECK(H5Dclose(d) >= 0);
            CHECK(os_close(txn) == OS_OK);
            CHECK(os_abort(txn) == OS_OK);
            CHECK(os_free(&txn) == OS_OK);
        }
        CHECK(os_store_free(&store) == OS_OK);
    }
    {
        auto local     = local_store_t::open({dir / "lineage", dir / "external", false}).value();
        out.commit_eof = read_commit(*local, child).value().eof;
        out.tree       = inspect_tree(*local, child);
    }

    buffers_t buffers;
    for (const auto &s : out.plan)
        buffers.emplace_back(size_t(s.rows) * s.cols);

    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = true;
    auto         &run   = out.run;
    os_store_t   *store{};
    store_guard_t store_guard{store, &guard.keep};
    CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir) == OS_OK);
    os_info_t info;
    {
        clear_reads(buffers);
        const auto cold_started = steady::now();
        run.enter("cold_open");
        auto        txn1 = begin(store, OS_COMMIT, child, info);
        txn_guard_t guard1{txn1, -1, &guard.keep};
        CHECK(child == info.pin);
        hid_t file1{};
        auto  d1 = open_reads(txn1, a.raw_off(), file1);
        guard1.d = d1;
        run.enter("cold_read");
        read_plan(run, d1, out.plan, buffers);
        out.cold_ns = ns_since(cold_started);
        run.enter("verify");
        verify_reads(out.plan, buffers);
        clear_reads(buffers);
        const auto warm_started = steady::now();
        run.enter("warm_read");
        read_plan(run, d1, out.plan, buffers);
        out.warm_ns = ns_since(warm_started);
        run.enter("verify");
        verify_reads(out.plan, buffers);
        clear_reads(buffers);
        run.enter("cold_close");
        guard1.d = -1;
        CHECK(H5Dclose(d1) >= 0);
        CHECK(os_close(txn1) == OS_OK);
        CHECK(os_abort(txn1) == OS_OK);
        CHECK(os_free(&txn1) == OS_OK);
    }
    {
        const auto reopen_started = steady::now();
        run.enter("reopen_open");
        auto        txn2 = begin(store, OS_COMMIT, child, info);
        txn_guard_t guard2{txn2, -1, &guard.keep};
        CHECK(child == info.pin);
        hid_t file2{};
        auto  d2 = open_reads(txn2, a.raw_off(), file2);
        guard2.d = d2;
        run.enter("reopen_read");
        read_plan(run, d2, out.plan, buffers);
        out.reopen_ns = ns_since(reopen_started);
        run.enter("verify");
        verify_reads(out.plan, buffers);
        run.enter("reopen_close");
        guard2.d = -1;
        CHECK(H5Dclose(d2) >= 0);
        CHECK(os_close(txn2) == OS_OK);
        CHECK(os_abort(txn2) == OS_OK);
        CHECK(os_free(&txn2) == OS_OK);
    }
    run.stop();
    CHECK(os_store_free(&store) == OS_OK);
    aggregate(run);
    return out;
}

struct scope_stats_t {
    uint64_t draw{}, meta{}, get_calls{}, get_bytes{}, node_calls{}, node_bytes{}, stat_calls{}, stat_bytes{};
    bool     operator==(const scope_stats_t &) const = default;
};

scope_stats_t
scope_stats(const run_t &run, const std::vector<std::string> &phases)
{
    scope_stats_t s;
    for (const auto &p : phases) {
        const auto draw = run.sum(vfd, p, "read_DRAW");
        s.draw += draw;
        s.meta += run.sum_prefix(vfd, p, "read_") - draw;
        s.get_calls += run.sum_any(store, p, "get_");
        s.get_bytes += run.sum_prefix(store, p, "get_");
        s.node_calls += run.sum_any(store, p, "get_immutable_node");
        s.node_bytes += run.sum_prefix(store, p, "get_immutable_node");
        s.stat_calls += run.sum_any(store, p, "stat_");
        s.stat_bytes += run.sum_prefix(store, p, "stat_");
    }
    return s;
}

void
append_scope(std::ostream &out, const scope_stats_t &s)
{
    out << ',' << s.draw << ',' << s.meta << ',' << s.get_calls << ',' << s.get_bytes << ',' << s.node_calls
        << ',' << s.node_bytes << ',' << s.stat_calls << ',' << s.stat_bytes;
}

std::string
reads_csv(const reads_args_t &a)
{
    const std::string policy = map_policy();
    const auto        r      = run_reads(a);
    const auto       &run    = r.run;
    const auto       &l      = a.l;
    const uint64_t    want   = reads_bytes(r.plan);
    const auto        cold   = scope_stats(run, {"cold_open", "cold_read"});
    const auto        warm   = scope_stats(run, {"warm_read"});
    const auto        reopen = scope_stats(run, {"reopen_open", "reopen_read"});
    const auto        open_s = scope_stats(run, {"cold_open"});

    // Reads never write, and closing a session never touches the store or the driver.
    CHECK(run.total(store, "put_") == 0 && run.total(store, "put_", true) == 0);
    CHECK(run.total(vfd, "write_") == 0 && run.total(vfd, "write_", true) == 0);
    for (const char *p : {"cold_close", "reopen_close"}) {
        CHECK(run.sum_any(vfd, p, "read_") == 0 && run.sum_any(vfd, p, "write_") == 0);
        for (const char *op : {"get_", "put_", "stat_"})
            CHECK(run.sum_any(store, p, op) == 0);
    }
    CHECK(run.sum_any(vfd, "verify", "") == 0 && run.sum_any(store, "verify", "") == 0);
    for (const char *p : {"cold_read", "warm_read", "reopen_read"}) {
        CHECK(run.sum(logical, p, "H5Dread", false) == r.plan.size());
        CHECK(run.sum(logical, p, "H5Dread") == want);
    }
    if (!l.scaleoffset)
        CHECK(r.storage == layout_dataset_bytes);
    else
        CHECK(r.storage > 0 && r.storage < layout_dataset_bytes);
    CHECK(r.commit_eof > r.storage);
    CHECK(policy == "hybrid" || r.tree.native_extents == 0);
    CHECK(open_s.get_calls >= 1 && open_s.get_bytes > 0);
    CHECK(cold.get_calls > open_s.get_calls && cold.get_bytes > open_s.get_bytes);
    CHECK(cold.node_calls >= 1 && cold.node_bytes > 0);
    CHECK(warm.node_calls == 0 && warm.node_bytes == 0);
    CHECK(warm.get_bytes <= cold.get_bytes - open_s.get_bytes);
    const bool chunked = l.chunk_rows != 0;
    if (chunked && a.cache == "default" && a.pattern == "hot_tile")
        CHECK(warm.draw == 0 && warm.get_calls == 0 && warm.get_bytes == 0 && warm.stat_calls == 0);
    if (a.raw_off() || (!chunked && a.pattern == "seq_full"))
        CHECK(warm.draw > 0 && warm.get_calls > 0 && warm.get_bytes > 0);
    CHECK(reopen == cold);
    CHECK(cold.stat_bytes == 0 && warm.stat_bytes == 0 && reopen.stat_bytes == 0);
    CHECK(r.cold_ns > 0 && r.warm_ns > 0 && r.reopen_ns > 0);

    std::ostringstream out;
    out << "policy,layout,cache,pattern,filter,dataset_bytes,chunk_rows,chunk_cols,chunk_bytes,"
           "storage_bytes,commit_eof,commit_height,tree_nodes,leaf_nodes,native_extents,logical_calls,"
           "logical_bytes,cold_open_get_calls,cold_open_get_bytes";
    for (const char *scope : {"cold", "warm", "reopen"})
        for (const char *field : {"vfd_draw_read_bytes", "vfd_meta_read_bytes", "get_calls", "get_bytes",
                                  "node_get_calls", "node_get_bytes", "stat_calls", "stat_bytes"})
            out << ',' << scope << '_' << field;
    out << ",cold_ns,warm_ns,reopen_ns\n";
    out << policy << ',' << l.name << ',' << a.cache << ',' << a.pattern << ',' << l.filter() << ','
        << layout_dataset_bytes << ',' << l.chunk_rows << ',' << l.chunk_cols << ',' << l.chunk_bytes() << ','
        << r.storage << ',' << r.commit_eof << ',' << r.tree.height << ',' << r.tree.tree_nodes << ','
        << r.tree.leaf_nodes << ',' << r.tree.native_extents << ',' << r.plan.size() << ',' << want << ','
        << open_s.get_calls << ',' << open_s.get_bytes;
    append_scope(out, cold);
    append_scope(out, warm);
    append_scope(out, reopen);
    out << ',' << r.cold_ns << ',' << r.warm_ns << ',' << r.reopen_ns << '\n';
    return out.str();
}

// Drops the three trailing timing columns of every line.
std::string
without_reads_time(const std::string &csv_text)
{
    std::string        out;
    std::istringstream in(csv_text);
    for (std::string line; std::getline(in, line);) {
        for (int i = 0; i < 3; ++i)
            line.resize(line.rfind(','));
        out += line + '\n';
    }
    return out;
}

void
check_reads()
{
    size_t tuples = 0;
    for (const auto *ln : reads_layout_names)
        for (const auto *cn : reads_cache_names)
            for (const auto *pn : reads_pattern_names) {
                const auto p = parse_reads({ln, cn, pn});
                CHECK(std::string(p.l.name) == ln && p.cache == cn && p.pattern == pn);
                const auto        plan  = reads_plan(pn);
                const std::string name  = pn;
                const size_t      calls = name == "random_4k" ? 32 : 16;
                const uint64_t    bytes = name == "seq_full"      ? 4194304
                                          : name == "hot_tile"    ? 262144
                                          : name == "strided_col" ? 65536
                                                                  : 131072;
                CHECK(plan.size() == calls && reads_bytes(plan) == bytes);
                std::set<std::pair<uint32_t, uint32_t>> chunks;
                for (const auto &s : plan) {
                    CHECK(s.rows && s.cols);
                    CHECK(s.row0 + s.rows <= layout_rows && s.col0 + s.cols <= layout_cols);
                    chunks.emplace(s.row0 / 128, s.col0 / 128);
                }
                // Coordinates and coverage are checked here independently of reads_plan().
                if (name == "seq_full") {
                    std::vector<uint8_t> seen(size_t(layout_rows) * layout_cols, 0);
                    for (size_t k = 0; k < plan.size(); ++k) {
                        const auto &s = plan[k];
                        CHECK(s.row0 == k * 64 && s.col0 == 0 && s.rows == 64 && s.cols == 1024);
                        for (uint32_t r = 0; r < s.rows; ++r)
                            for (uint32_t c = 0; c < s.cols; ++c)
                                ++seen[size_t(s.row0 + r) * layout_cols + s.col0 + c];
                    }
                    CHECK(std::all_of(seen.begin(), seen.end(), [](uint8_t n) { return n == 1; }));
                }
                else if (name == "hot_tile") {
                    const uint32_t quad[4][2] = {{256, 256}, {256, 320}, {320, 256}, {320, 320}};
                    unsigned       visits[4]  = {};
                    for (size_t k = 0; k < plan.size(); ++k) {
                        const auto &s = plan[k];
                        CHECK(s.row0 == quad[k % 4][0] && s.col0 == quad[k % 4][1]);
                        CHECK(s.rows == 64 && s.cols == 64);
                        for (int q = 0; q < 4; ++q)
                            visits[q] += s.row0 == quad[q][0] && s.col0 == quad[q][1];
                    }
                    for (const auto v : visits)
                        CHECK(v == 4);
                }
                else if (name == "strided_col") {
                    for (size_t k = 0; k < plan.size(); ++k) {
                        const auto &s = plan[k];
                        CHECK(s.row0 == 256 && s.col0 == k * 64 && s.rows == 128 && s.cols == 8);
                    }
                }
                else {
                    for (size_t k = 0; k < plan.size(); ++k) {
                        const auto &s     = plan[k];
                        const auto  c_idx = (k * 19 + 7) % 64, sub = (k * 3) % 16;
                        CHECK(s.row0 == (c_idx / 8) * 128 + (sub / 4) * 32);
                        CHECK(s.col0 == (c_idx % 8) * 128 + (sub % 4) * 32);
                        CHECK(s.rows == 32 && s.cols == 32);
                    }
                    CHECK(chunks.size() == 32);
                }
                ++tuples;
            }
    CHECK(tuples == 24);
    CHECK(throws([] { parse_reads({}); }));
    CHECK(throws([] { parse_reads({"contiguous"}); }));
    CHECK(throws([] { parse_reads({"contiguous", "default"}); }));
    CHECK(throws([] { parse_reads({"contiguous", "default", "seq_full", "extra"}); }));
    for (const auto *b : {"", "CONTIGUOUS", "chunk_4k", "unknown"})
        CHECK(throws([&] { parse_reads({b, "default", "seq_full"}); }));
    for (const auto *b : {"", "DEFAULT", "unknown"})
        CHECK(throws([&] { parse_reads({"contiguous", b, "seq_full"}); }));
    for (const auto *b : {"", "SEQ_FULL", "unknown"})
        CHECK(throws([&] { parse_reads({"contiguous", "default", b}); }));

    struct case_t {
        const char *layout, *cache, *pattern;
    };
    const std::string                                         policy = map_policy();
    std::map<std::string, std::map<std::string, std::string>> rows;
    for (const auto &c :
         {case_t{"contiguous", "default", "hot_tile"}, case_t{"chunk_64k", "default", "hot_tile"},
          case_t{"scaleoffset_64k", "raw_off", "random_4k"}}) {
        const auto        args = parse_reads({c.layout, c.cache, c.pattern});
        const std::string x = reads_csv(args), y = reads_csv(args);
        CHECK(without_reads_time(x) == without_reads_time(y));
        std::istringstream in(x);
        std::string        header, row, extra;
        CHECK(std::getline(in, header) && std::getline(in, row) && !std::getline(in, extra));
        const auto names = split_csv(header), v = split_csv(row);
        CHECK(names.size() == 46 && v.size() == 46);
        CHECK(names[0] == "policy" && names[19] == "cold_vfd_draw_read_bytes" &&
              names[30] == "warm_get_bytes" && names[43] == "cold_ns" && names[45] == "reopen_ns");
        auto &m = rows[std::string(c.layout) + "/" + c.cache + "/" + c.pattern];
        for (size_t i = 0; i < names.size(); ++i)
            m[names[i]] = v[i];
        CHECK(m.at("policy") == policy && m.at("layout") == c.layout && m.at("cache") == c.cache &&
              m.at("pattern") == c.pattern);
    }
    CHECK(rows.at("chunk_64k/default/hot_tile").at("warm_get_bytes") == "0");
    CHECK(std::stoull(rows.at("scaleoffset_64k/raw_off/random_4k").at("warm_get_bytes")) > 0);
}

// ---- M7.9c: publication and history scaling ---------------------------------------------------
constexpr unsigned history_depths[]      = {1, 4, 16, 64};
const char *const  history_workloads[]   = {"hot_4k", "rolling_4k", "cross_extent_4k"};
constexpr uint64_t history_dataset_bytes = 4 * k_extent_bytes;
constexpr hsize_t  history_elements      = history_dataset_bytes / word;
constexpr hsize_t  history_step_elements = 1024;

struct history_args_t {
    unsigned    depth{};
    std::string workload;
};

history_args_t
parse_history(const std::vector<std::string> &args)
{
    if (args.size() != 2)
        throw std::invalid_argument("history needs DEPTH hot_4k|rolling_4k|cross_extent_4k");
    const auto depth = parse_count(args[0], 1, 64, "DEPTH");
    if (!std::binary_search(std::begin(history_depths), std::end(history_depths), depth))
        throw std::invalid_argument("unsupported history depth");
    if (!one_of(args[1], history_workloads))
        throw std::invalid_argument("unknown history workload " + args[1]);
    map_policy();
    return {depth, args[1]};
}

// Injective in (t, element) and disjoint from original() and updated_1(), whose magnitudes stay below 2^21.
int32_t
history_step_value(unsigned t, hsize_t i)
{
    return -int32_t((uint32_t(t) << 21) | uint32_t(i));
}

// File address of step t (1-based) of the workload.
uint64_t
history_address(const std::string &workload, uint64_t base, unsigned t)
{
    if (workload == "hot_4k")
        return base;
    if (workload == "rolling_4k")
        return base + uint64_t((t - 1) % 256) * 4096;
    return base + uint64_t((t - 1) % 3) * k_extent_bytes + uint64_t(((t - 1) / 3) % 256) * 4096;
}

struct history_run_t {
    history_args_t        a;
    haddr_t               offset{};
    uint64_t              base{};
    std::vector<uint64_t> addresses;
    run_t                 run;
    tree_t                origin_tree, tip_tree;
    uint64_t first_ns{}, last_ns{}, chain_ns{}, branch_ns{}, tip_ns{}, mid_ns{}, origin_ns{}, reconcile_ns{};
    uint64_t packs{}, pack_bytes{}, nodes{}, node_bytes{}, commits{}, commit_bytes{};
};

void
count_files(const fs::path &dir, uint64_t &files, uint64_t &bytes)
{
    for (const auto &e : fs::recursive_directory_iterator(dir))
        if (e.is_regular_file()) {
            const auto size = e.file_size();
            if (dir.filename() == "nodes")
                CHECK(valid_node_size(size));
            ++files;
            bytes += size;
        }
}

// M8.9e: publish two native snapshots per fresh store. Only the second write
// replaces data, so the historical union includes both shared and retired nodes.
void
adaptive_csv()
{
    constexpr size_t page = 1u << k_extent_page_log2, regions = 10, pages = regions * k_node_fanout_m1;
    std::cout << "case,mapped_pages,native_extents,reachable_nodes,reachable_bytes,reachable_dense_bytes,"
                 "history_nodes,history_bytes,history_dense_bytes\n";
    for (std::string_view name : {"random20", "dense", "hybrid"}) {
        char tmpl[] = "adaptive-XXXXXX";
        CHECK(mkdtemp(tmpl));
        struct cleanup_t {
            fs::path dir;
            ~cleanup_t()
            {
                std::error_code ec;
                fs::remove_all(dir, ec);
            }
        } cleanup{fs::absolute(tmpl)};
        const auto &dir = cleanup.dir;
        fs::create_directory(dir / "external");
        auto           local   = local_store_t::open({dir / "lineage", dir / "external", true}).value();
        auto           journal = objstore_test::native_journal(dir);
        genesis_spec_t spec;
        spec.branch = "main";
        CHECK(create_genesis(*local, *journal, spec).status == publish_status_t::published);
        engine_config_t config;
        const bool      sparse = name == "random20", hybrid = name == "hybrid";
        config.map_policy = hybrid ? map_policy_t::hybrid : map_policy_t::fixed;
        std::vector<std::byte> image(pages * page), actual(image.size());
        std::set<size_t>       selected;
        if (sparse) {
            std::mt19937 rng(89);
            while (selected.size() < pages / 5)
                selected.insert(rng() % pages);
        }
        std::map<std::string, uint64_t> history;
        for (unsigned step = 0; step < 2; ++step) {
            auto writer = session_t::open_branch_write(*local, *journal, "main", config).value();
            CHECK(writer->set_eoa(image.size()));
            auto write = [&](size_t first, size_t count) {
                auto data = std::span(image).subspan(first * page, count * page);
                for (size_t i = 0; i < count; ++i)
                    std::fill_n(data.begin() + i * page, page, std::byte(1 + (first + i + step) % 251));
                CHECK(writer->write(first * page, data));
            };
            if (step)
                write(sparse ? *selected.begin() : 0, 1);
            else if (sparse) {
                for (auto p : selected)
                    write(p, 1);
            }
            else
                write(0, pages);
            CHECK(writer->truncate());
            const auto result = writer->publish();
            CHECK(result.status == publish_status_t::published);
            auto reader = session_t::open_commit(*local, result.commit_id, config).value();
            CHECK(reader->eof() == image.size() && reader->set_eoa(image.size()));
            CHECK(reader->read(0, actual) && actual == image);
            std::map<std::string, uint64_t> reachable;
            const auto tree = inspect_tree(*local, format_hex64(result.commit_id), &reachable);
            CHECK(tree.native_extents == (hybrid ? regions - step : 0));
            CHECK(tree.height == 2 && tree.leaf_nodes + tree.native_extents == regions);
            history.insert(reachable.begin(), reachable.end());
            if (!step)
                continue;
            uint64_t files = 0, bytes = 0, tip = 0, total = 0;
            count_files(dir / "lineage" / "nodes", files, bytes);
            for (const auto &[id, size] : reachable)
                tip += size;
            for (const auto &[id, size] : history)
                total += size;
            CHECK(files == history.size() && bytes == total && total > tip);
            std::cout << name << ',' << (sparse ? selected.size() : pages) << ',' << tree.native_extents
                      << ',' << reachable.size() << ',' << tip << ','
                      << reachable.size() * k_node_total_bytes_m1 << ',' << files << ',' << total << ','
                      << files * k_node_total_bytes_m1 << '\n';
        }
    }
}

// Cold read of the whole dataset. The timer covers begin, open and the read, not the verification.
void
history_read(run_t &run, os_store_t *store, os_mode_t mode, const std::string &selector, const char *phase,
             const std::string &expected_pin, const std::vector<int32_t> &expect,
             std::vector<int32_t> &buffer, uint64_t &ns, bool *keep)
{
    std::fill(buffer.begin(), buffer.end(), 0);
    os_info_t info;
    run.enter(phase);
    const auto  t0  = steady::now();
    auto        txn = begin(store, mode, selector, info);
    txn_guard_t tg{txn, -1, keep};
    CHECK(info.pin == expected_pin);
    hid_t      file{};
    h5_guard_t d(open(txn, file), H5Dclose);
    slab_io(run, d, 0, history_elements, buffer, false);
    ns = ns_since(t0);
    run.enter("verify");
    CHECK(buffer == expect);
    run.enter(std::string(phase) + "_close");
    d.close();
    CHECK(os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
}

history_run_t
run_history(const history_args_t &a)
{
    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = false;
    struct trace_off_t {
        ~trace_off_t()
        {
            nt::trace().enabled = false;
        }
    } trace_off;

    char tmpl[] = "native-traffic-XXXXXX";
    CHECK(mkdtemp(tmpl));
    struct guard_t {
        fs::path d;
        bool     keep{false}; // an unreleased transaction may own a live journal in d
        ~guard_t()
        {
            if (keep)
                return;
            std::error_code ec;
            fs::remove_all(d, ec);
        }
    } guard{[&] {
        std::error_code ec;
        auto            abs = fs::absolute(tmpl, ec);
        return ec ? fs::path(tmpl) : abs;
    }()};
    const auto &dir = guard.d;

    history_run_t out;
    out.a                 = a;
    const auto     offset = setup(dir, history_elements);
    const uint64_t base   = ((offset + k_extent_bytes - 1) / k_extent_bytes) * k_extent_bytes;
    CHECK(offset % word == 0 && base + 3 * k_extent_bytes <= offset + history_dataset_bytes);
    out.offset = offset;
    out.base   = base;

    // Everything below that is not timed is prepared here, before the trace starts.
    const unsigned                    depth    = a.depth;
    const unsigned                    mid_step = depth / 2;
    std::vector<std::vector<int32_t>> payloads;
    std::vector<hsize_t>              starts;
    std::vector<int32_t>              mid_expect(history_elements), tip_expect(history_elements),
        origin_expect(history_elements), buffer(history_elements);
    for (hsize_t i = 0; i < history_elements; ++i)
        origin_expect[i] = updated_1(i);
    tip_expect = origin_expect;
    if (mid_step == 0)
        mid_expect = origin_expect;
    for (unsigned t = 1; t <= depth; ++t) {
        const auto addr = history_address(a.workload, base, t);
        CHECK(addr % word == 0 && addr >= offset && addr + 4096 <= offset + history_dataset_bytes);
        out.addresses.push_back(addr);
        const hsize_t start = (addr - offset) / word;
        starts.push_back(start);
        auto &p = payloads.emplace_back(history_step_elements);
        for (hsize_t j = 0; j < history_step_elements; ++j) {
            p[j]                  = history_step_value(t, start + j);
            tip_expect[start + j] = p[j];
        }
        if (t == mid_step)
            mid_expect = tip_expect;
    }

    // Untraced origin commit C_0. Its ref update is applied but unacknowledged, so the transaction
    // stays OS_UNRESOLVED on this store until the traced reconciliation.
    os_store_t   *store{};
    store_guard_t store_guard{store, &guard.keep};
    CHECK(os_store_open((dir / "lineage").c_str(), (dir / "external").c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir) == OS_OK);
    os_info_t   info;
    auto        t_origin = begin(store, OS_UPDATE, "main", info);
    txn_guard_t origin_guard{t_origin, -1, &guard.keep};
    {
        hid_t      file{};
        h5_guard_t d(open(t_origin, file), H5Dclose);
        nt::trace().phase = "setup";
        run_t scratch;
        slab_io(scratch, d, 0, history_elements, origin_expect, true);
        d.close();
    }
    CHECK(os_close(t_origin) == OS_OK);
    CHECK(os_decide(t_origin, 1) == OS_OK);
    nt::trace().fault = nt::fault_t::ref_unknown;
    CHECK(os_publish(t_origin) == OS_UNKNOWN && nt::trace().fault == nt::fault_t::none);
    CHECK(os_info(t_origin, &info) == OS_OK && info.state == OS_UNRESOLVED);
    const std::string origin_pin = info.attempted;
    CHECK(origin_pin.size() == 64);

    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = true;
    auto       &run     = out.run;
    std::string mid_pin = origin_pin, tip_pin;
    for (unsigned t = 1; t <= depth; ++t) {
        const std::string phase = "step_" + std::to_string(t);
        run.enter(phase);
        const auto t0 = steady::now();
        {
            auto        txn = begin(store, OS_UPDATE, "main", info);
            txn_guard_t tg{txn, -1, &guard.keep};
            hid_t       file{};
            h5_guard_t  d(open(txn, file), H5Dclose);
            slab_io(run, d, starts[t - 1], history_step_elements, payloads[t - 1], true);
            d.close();
            CHECK(os_close(txn) == OS_OK);
            CHECK(os_decide(txn, 1) == OS_OK);
            CHECK(os_publish(txn) == OS_OK);
            CHECK(os_info(txn, &info) == OS_OK && info.state == OS_PUBLISHED);
            const std::string step_pin = info.attempted;
            CHECK(step_pin.size() == 64 && os_free(&txn) == OS_OK);
            const auto dt = ns_since(t0);
            if (t == 1)
                out.first_ns = dt;
            if (t == depth)
                out.last_ns = dt;
            out.chain_ns += dt;
            if (t == mid_step)
                mid_pin = step_pin;
            if (t == depth)
                tip_pin = step_pin;
        }
    }

    history_read(run, store, OS_BRANCH, "main", "branch", tip_pin, tip_expect, buffer, out.branch_ns,
                 &guard.keep);
    history_read(run, store, OS_COMMIT, tip_pin, "tip", tip_pin, tip_expect, buffer, out.tip_ns, &guard.keep);
    history_read(run, store, OS_COMMIT, mid_pin, "mid", mid_pin, mid_expect, buffer, out.mid_ns, &guard.keep);
    history_read(run, store, OS_COMMIT, origin_pin, "origin", origin_pin, origin_expect, buffer,
                 out.origin_ns, &guard.keep);

    run.enter("reconcile");
    const auto    r0 = steady::now();
    os_recovery_t proof{};
    CHECK(os_reconcile(t_origin, depth + 1, &proof) == OS_OK);
    out.reconcile_ns = ns_since(r0);
    run.enter("end");
    CHECK(proof.outcome == OS_PROOF_OK && !proof.attempted && !proof.retryable && !proof.backend_violation);
    CHECK(os_info(t_origin, &info) == OS_OK && info.state == OS_PUBLISHED);
    CHECK(os_free(&t_origin) == OS_OK);
    run.stop();
    CHECK(os_store_free(&store) == OS_OK);
    aggregate(run);

    count_files(dir / "lineage" / "packs", out.packs, out.pack_bytes);
    count_files(dir / "lineage" / "nodes", out.nodes, out.node_bytes);
    count_files(dir / "lineage" / "commits", out.commits, out.commit_bytes);
    auto local      = local_store_t::open({dir / "lineage", dir / "external", false}).value();
    out.origin_tree = inspect_tree(*local, origin_pin);
    out.tip_tree    = inspect_tree(*local, tip_pin);
    return out;
}

const char *const history_header =
    "policy,depth,workload,dataset_bytes,dataset_offset,step_logical_bytes,total_logical_bytes,unique_pages,"
    "touched_extents,origin_height,origin_tree_nodes,origin_native_extents,tip_height,tip_tree_nodes,"
    "tip_leaf_nodes,tip_native_extents,first_get_bytes,first_put_bytes,last_get_calls,last_get_bytes,"
    "last_put_calls,last_put_bytes,last_node_bytes,last_created_immutable_bytes,total_get_calls,"
    "total_get_bytes,total_put_calls,total_put_bytes,total_created_immutable_bytes,stored_packs,"
    "stored_pack_bytes,stored_nodes,stored_node_bytes,stored_commits,stored_commit_bytes,"
    "stored_immutable_bytes,branch_get_calls,branch_get_bytes,tip_get_calls,tip_get_bytes,"
    "tip_node_get_calls,mid_get_calls,mid_get_bytes,origin_get_calls,origin_get_bytes,"
    "origin_node_get_calls,reconcile_commit_get_calls,reconcile_get_calls,reconcile_get_bytes,first_ns,"
    "last_ns,chain_ns,branch_ns,tip_ns,mid_ns,origin_ns,reconcile_ns";

uint64_t
created_in(const run_t &run, const std::string &phase)
{
    uint64_t created = 0;
    for (const auto &[key, c] : run.cells) {
        const auto &[index, kind, name] = key;
        if (kind == store && run.phases[index] == phase && name.starts_with("put_immutable"))
            created += c.stored;
    }
    return created;
}

std::string
history_csv(const history_args_t &a)
{
    const std::string policy = map_policy();
    const auto        r      = run_history(a);
    const auto       &run    = r.run;
    const unsigned    depth  = a.depth;

    std::vector<std::string> steps;
    for (unsigned t = 1; t <= depth; ++t)
        steps.push_back("step_" + std::to_string(t));
    for (const auto &p : run.phases) {
        const bool read = p == "branch" || p == "tip" || p == "mid" || p == "origin";
        const bool shut = p == "verify" || p.ends_with("_close");
        if (p.starts_with("step_")) {
            CHECK(run.sum(logical, p, "H5Dwrite", false) == 1 && run.sum(logical, p, "H5Dwrite") == 4096);
            CHECK(run.sum(store, p, "put_immutable_commit", false) == 1);
            CHECK(run.sum(store, p, "put_ref", false) == 1);
            CHECK(run.sum(store, p, "put_immutable_pack", false) >= 1);
            CHECK(run.sum(store, p, "put_immutable_node", false) >= 1);
        }
        if (read || shut || p == "reconcile") {
            CHECK(run.sum_any(store, p, "put_") == 0 && run.sum_any(vfd, p, "write_") == 0);
        }
        if (shut)
            CHECK(run.sum_any(store, p, "") == 0 && run.sum_any(vfd, p, "read_") == 0 &&
                  run.sum_any(vfd, p, "write_") == 0);
    }
    CHECK(run.phases.size() >= depth);
    CHECK(r.commits == depth + 2 && r.node_bytes > 0);
    const uint64_t immutable = r.pack_bytes + r.node_bytes + r.commit_bytes;

    auto       scope  = [&](const std::vector<std::string> &phases) { return scope_stats(run, phases); };
    const auto branch = scope({"branch"}), tip = scope({"tip"}), mid = scope({"mid"}),
               origin = scope({"origin"}), reconcile = scope({"reconcile"});
    CHECK(branch.get_calls == tip.get_calls + 1 && branch.get_bytes == tip.get_bytes + k_ref_encoded_size);
    CHECK(run.sum_any(store, "reconcile", "put_") == 0 && run.sum_any(store, "reconcile", "stat_") == 0);
    CHECK(run.sum_any(store, "reconcile", "get_ref") == 1 &&
          run.sum(store, "reconcile", "get_ref") == k_ref_encoded_size);
    const uint64_t walk = run.sum_any(store, "reconcile", "get_immutable_commit");
    CHECK(walk == depth + 2 && reconcile.get_calls == depth + 3);

    if (policy == "fixed")
        CHECK(r.origin_tree.native_extents == 0 && r.tip_tree.native_extents == 0);
    else {
        // Reusing staged page zero preserves the first extent only until the first update.
        const unsigned touched = a.workload == "cross_extent_4k" ? std::min(depth, 3u) : 1u;
        CHECK(r.origin_tree.native_extents == 4 && r.origin_tree.leaf_nodes == 1);
        CHECK(r.tip_tree.native_extents == 4 - 1 - touched && r.tip_tree.leaf_nodes == 2 + touched);
    }

    std::set<uint64_t> pages, extents;
    for (const auto addr : r.addresses) {
        pages.insert(addr >> k_extent_page_log2);
        extents.insert(addr / k_extent_bytes);
    }

    uint64_t total_get_calls{}, total_get_bytes{}, total_put_calls{}, total_put_bytes{}, total_created{};
    for (const auto &p : steps) {
        total_get_calls += run.sum_any(store, p, "get_");
        total_get_bytes += run.sum_prefix(store, p, "get_");
        total_put_calls += run.sum_any(store, p, "put_");
        total_put_bytes += run.sum_prefix(store, p, "put_");
        total_created += created_in(run, p);
    }
    CHECK(run.total(store, "put_") == total_put_calls);
    const auto &first = steps.front(), &last = steps.back();

    std::ostringstream out;
    out << history_header << '\n';
    out << policy << ',' << depth << ',' << a.workload << ',' << history_dataset_bytes << ',' << r.offset
        << ',' << 4096 << ',' << 4096 * depth << ',' << pages.size() << ',' << extents.size() << ','
        << r.origin_tree.height << ',' << r.origin_tree.tree_nodes << ',' << r.origin_tree.native_extents
        << ',' << r.tip_tree.height << ',' << r.tip_tree.tree_nodes << ',' << r.tip_tree.leaf_nodes << ','
        << r.tip_tree.native_extents << ',' << run.sum_prefix(store, first, "get_") << ','
        << run.sum_prefix(store, first, "put_") << ',' << run.sum_any(store, last, "get_") << ','
        << run.sum_prefix(store, last, "get_") << ',' << run.sum_any(store, last, "put_") << ','
        << run.sum_prefix(store, last, "put_") << ',' << run.sum(store, last, "put_immutable_node") << ','
        << created_in(run, last) << ',' << total_get_calls << ',' << total_get_bytes << ',' << total_put_calls
        << ',' << total_put_bytes << ',' << total_created << ',' << r.packs << ',' << r.pack_bytes << ','
        << r.nodes << ',' << r.node_bytes << ',' << r.commits << ',' << r.commit_bytes << ',' << immutable
        << ',' << branch.get_calls << ',' << branch.get_bytes << ',' << tip.get_calls << ',' << tip.get_bytes
        << ',' << tip.node_calls << ',' << mid.get_calls << ',' << mid.get_bytes << ',' << origin.get_calls
        << ',' << origin.get_bytes << ',' << origin.node_calls << ',' << walk << ',' << reconcile.get_calls
        << ',' << reconcile.get_bytes << ',' << r.first_ns << ',' << r.last_ns << ',' << r.chain_ns << ','
        << r.branch_ns << ',' << r.tip_ns << ',' << r.mid_ns << ',' << r.origin_ns << ',' << r.reconcile_ns
        << '\n';
    return out.str();
}

// Drops the last `count` columns of every line.
std::string
without_trailing_times(const std::string &csv_text, int count)
{
    std::string        out;
    std::istringstream in(csv_text);
    for (std::string line; std::getline(in, line);) {
        for (int i = 0; i < count; ++i)
            line.resize(line.rfind(','));
        out += line + '\n';
    }
    return out;
}

void
check_history()
{
    for (const auto d : history_depths)
        for (const auto *w : history_workloads) {
            const auto p = parse_history({std::to_string(d), w});
            CHECK(p.depth == d && p.workload == w);
        }
    CHECK(throws([] { parse_history({}); }));
    CHECK(throws([] { parse_history({"4"}); }));
    CHECK(throws([] { parse_history({"4", "hot_4k", "extra"}); }));
    for (const auto *d : {"0", "2", "3", "65", "-4", "4x", ""})
        CHECK(throws([&] { parse_history({d, "hot_4k"}); }));
    for (const auto *w : {"", "HOT_4K", "tail_4k"})
        CHECK(throws([&] { parse_history({"4", w}); }));

    // Values are distinct across the original, the origin commit and every step, in every element.
    for (hsize_t i = 0; i < history_elements; i += 1021) {
        std::set<int32_t> seen{original(i), updated_1(i)};
        CHECK(seen.size() == 2);
        for (unsigned t = 1; t <= 64; ++t)
            CHECK(seen.insert(history_step_value(t, i)).second);
    }
    CHECK(history_step_value(1, history_elements - 1) != updated_1(history_elements - 1));

    struct case_t {
        unsigned    depth;
        const char *workload;
    };
    uint64_t origin_bytes = 0;
    for (const auto &c : {case_t{1, "hot_4k"}, case_t{4, "rolling_4k"}, case_t{4, "cross_extent_4k"}}) {
        const auto        args = parse_history({std::to_string(c.depth), c.workload});
        const std::string x = history_csv(args), y = history_csv(args);
        CHECK(without_trailing_times(x, 8) == without_trailing_times(y, 8));
        std::istringstream in(x);
        std::string        header, row, extra;
        CHECK(std::getline(in, header) && std::getline(in, row) && !std::getline(in, extra));
        const auto names = split_csv(header), v = split_csv(row);
        CHECK(names.size() == 57 && v.size() == 57);
        CHECK(names == split_csv(history_header));
        std::map<std::string, std::string> m;
        for (size_t i = 0; i < names.size(); ++i)
            m[names[i]] = v[i];
        auto n = [&](const char *k) { return std::stoull(m.at(k)); };
        CHECK(m.at("policy") == map_policy() && n("depth") == c.depth && m.at("workload") == c.workload);
        CHECK(n("reconcile_get_calls") == c.depth + 3);
        CHECK(n("branch_get_bytes") == n("tip_get_bytes") + k_ref_encoded_size);
        CHECK(n("stored_commits") == c.depth + 2);
        if (!origin_bytes)
            origin_bytes = n("origin_get_bytes");
        CHECK(n("origin_get_bytes") == origin_bytes);
    }
}

void
check_trials()
{
    auto st = [](std::vector<uint64_t> v) { return summarize(std::move(v)); };
    // Known answers, unsorted input on purpose.
    CHECK((st({5, 1, 3, 2, 4}) == stats_t{5, 1, 3, 5, 5}));
    CHECK((st({4, 1, 3, 2}) == stats_t{4, 1, 2, 4, 4})); // even: floor((2+3)/2)
    CHECK((st({7}) == stats_t{1, 7, 7, 7, 7}));
    CHECK((st({9, 9, 9}) == stats_t{3, 9, 9, 9, 9}));
    CHECK((st({10, 20}) == stats_t{2, 10, 15, 20, 20}));
    std::vector<uint64_t> seq;
    for (uint64_t i = 20; i >= 1; --i)
        seq.push_back(i);
    CHECK((st(seq) == stats_t{20, 1, 10, 19, 20})); // rank ceil(19.0) = 19
    seq.push_back(21);
    CHECK((st(seq) == stats_t{21, 1, 11, 20, 21})); // rank ceil(19.95) = 20
    constexpr uint64_t big = std::numeric_limits<uint64_t>::max();
    CHECK((st({big, big - 1}) == stats_t{2, big - 1, big - 1, big, big}));
    CHECK((st({big, big}).median == big));
    CHECK(throws([] { summarize({}); }));

    // Argument parsing.
    auto ok = parse_trials({"--measured", "5", "--warmup", "2"});
    CHECK(ok.measured == 5 && ok.warmup == 2);
    ok = parse_trials({"--warmup", "0", "--measured", "1000"});
    CHECK(ok.measured == 1000 && ok.warmup == 0);
    const std::vector<std::vector<std::string>> bad = {
        {},
        {"--measured", "5"},
        {"--warmup", "1"},
        {"--measured", "0", "--warmup", "0"},
        {"--measured", "1001", "--warmup", "0"},
        {"--measured", "1", "--warmup", "101"},
        {"--measured", "-1", "--warmup", "0"},
        {"--measured", "+1", "--warmup", "0"},
        {"--measured", "1x", "--warmup", "0"},
        {"--measured", "", "--warmup", "0"},
        {"--measured", "9999999999", "--warmup", "0"},
        {"--measured", "1", "--warmup"},
        {"--measured", "1", "--measured", "2", "--warmup", "0"},
        {"--measured", "1", "--warmup", "0", "extra"},
        {"--count", "1", "--warmup", "0"},
        {"5", "2"},
    };
    for (const auto &a : bad)
        CHECK(throws([&] { parse_trials(a); }));

    // Aggregation over synthetic runs uses exactly the runs it is given, per phase.
    std::vector<run_t> runs(3);
    const uint64_t     ns[3][2] = {{30, 5}, {10, 7}, {20, 6}};
    for (int i = 0; i < 3; ++i) {
        runs[i].index("a");
        runs[i].index("b");
        runs[i].elapsed["a"] = std::chrono::nanoseconds(ns[i][0]);
        runs[i].elapsed["b"] = std::chrono::nanoseconds(ns[i][1]);
    }
    CHECK(stats_csv(runs) == "run,phase,samples,min_ns,median_ns,p95_ns,max_ns\n"
                             "native_read_update,a,3,10,20,30,30\n"
                             "native_read_update,b,3,5,6,7,7\n");
    runs[2].index("c");
    CHECK(throws([&] { stats_csv(runs); }));
    CHECK(throws([] { stats_csv({}); }));

    // Accounting comparison ignores time and catches a one-byte or one-call change.
    run_t x, y;
    for (auto *r : {&x, &y}) {
        r->add("base_full", logical, "H5Dread", 8);
        r->add("base_full", store, "get_external_range", 5);
    }
    x.elapsed["base_full"] = std::chrono::nanoseconds(1);
    y.elapsed["base_full"] = std::chrono::nanoseconds(999);
    CHECK(accounting_diff(x, y).empty());
    y.add("base_full", store, "get_external_range", 0);
    CHECK(!accounting_diff(x, y).empty());
    y = x;
    y.add("base_full", logical, "H5Dread", 1);
    x.add("base_full", logical, "H5Dread", 2);
    CHECK(!accounting_diff(x, y).empty());
}

std::string
run_trials(const trials_args_t &args)
{
    std::vector<run_t> measured;
    run_t              first;
    bool               have_first = false;
    for (unsigned i = 0; i < args.warmup + args.measured; ++i) {
        auto r = run_once();
        if (!have_first) {
            first      = r;
            have_first = true;
        }
        else
            CHECK(accounting_diff(first, r).empty());
        if (i >= args.warmup)
            measured.push_back(std::move(r));
    }
    return stats_csv(measured);
}
} // namespace

int
main(int argc, char **argv)
try {
    const std::string              mode = argc > 1 ? argv[1] : "csv";
    const std::vector<std::string> rest(argv + std::min(argc, 2), argv + argc);
    if (mode == "adaptive" && rest.empty()) {
        adaptive_csv();
        return 0;
    }
    if (mode == "sweep") {
        std::cout << sweep_csv(parse_sweep(rest));
        return 0;
    }
    if (mode == "locality") {
        parse_locality(rest);
        std::cout << locality_csv(rest[0]);
        return 0;
    }
    if (mode == "scaling") {
        std::cout << scaling_csv(parse_scaling(rest));
        return 0;
    }
    if (mode == "layout") {
        std::cout << layout_csv(parse_layout(rest));
        return 0;
    }
    if (mode == "reads") {
        std::cout << reads_csv(parse_reads(rest));
        return 0;
    }
    if (mode == "history") {
        std::cout << history_csv(parse_history(rest));
        return 0;
    }
    if (mode == "trials") {
        std::cout << run_trials(parse_trials(rest));
        return 0;
    }
    if (!rest.empty())
        throw std::invalid_argument("unexpected argument " + rest[0]);
    if (mode == "csv") {
        std::cout << csv(run_once(), true);
        return 0;
    }
    if (mode == "amplification") {
        std::cout << amplification_csv(run_once());
        return 0;
    }
    if (mode != "check")
        throw std::invalid_argument("unknown mode " + mode +
                                    " (csv, amplification, trials, sweep, locality, scaling, layout, reads, "
                                    "history, adaptive, check)");
    check_amplification();
    check_trials();
    check_sweep();
    check_locality();
    check_scaling();
    check_layout();
    check_reads();
    check_history();
    // Counts and bytes must repeat exactly. Only elapsed time may differ between runs.
    const auto a = run_once(), b = run_once();
    const auto first = csv(a, false);
    CHECK(first == csv(b, false));
    CHECK(amplification_csv(a) == amplification_csv(b));
    std::cout << "bench_native_traffic: two runs, " << std::count(first.begin(), first.end(), '\n') - 1
              << " accounting rows each, identical\n";
    return 0;
}
catch (const std::invalid_argument &e) {
    std::fprintf(stderr,
                 "bench_native_traffic: %s\nusage: bench_native_traffic [csv|amplification|adaptive|check]\n"
                 "       bench_native_traffic sweep BYTES aligned|shifted\n"
                 "       bench_native_traffic locality CASE\n"
                 "       bench_native_traffic scaling BYTES tail_4k|full_rewrite|demote_4k\n"
                 "       bench_native_traffic trials --measured N --warmup W\n"
                 "       bench_native_traffic layout LAYOUT WORKLOAD\n"
                 "       bench_native_traffic reads LAYOUT default|raw_off PATTERN\n"
                 "       bench_native_traffic history DEPTH hot_4k|rolling_4k|cross_extent_4k\n",
                 e.what());
    return 2;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "bench_native_traffic: %s\n", e.what());
    return 1;
}
