// M7.9a.3/.4: offline accounting of one native HDF5 read-then-update workload on a local store.
// Joins three layers per phase: logical dataset calls (counted here, around H5Dread and H5Dwrite),
// VFD callbacks and engine-to-store requests (both from the existing native test hooks). Counts only.
// No network, no credentials. See docs/m79a-native-traffic.md for the columns and the limits.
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

os_txn_t *
begin(os_store_t *store, os_mode_t mode, const std::string &selector, os_info_t &info)
{
    os_txn_t *t{};
    CHECK(test_begin(store, mode, selector.c_str(), nullptr, "logical.h5", 0, &t) == OS_OK);
    CHECK(os_info(t, &info) == OS_OK && info.state == OS_READY);
    return t;
}

hid_t
open(os_txn_t *t, hid_t &file)
{
    auto p = valid(H5Pcreate(H5P_FILE_ACCESS));
    CHECK(H5Pset_fapl_objstore(p, t) >= 0 && os_open(t, p, &file) == OS_OK && H5Pclose(p) >= 0);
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
walk_tree(object_store_t &store, const std::string &node_id, unsigned level, unsigned page_log2, tree_t &t)
{
    auto node = read_node_with_extents(store, node_id, uint8_t(page_log2)).value();
    CHECK(node.level == level);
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
            walk_tree(store, format_hex64(slot.object_id), level - 1, page_log2, t);
        else
            CHECK(slot.kind == slot_kind_t::empty ||
                  (slot.kind == slot_kind_t::external_extent && level == 1));
    }
}

tree_t
inspect_tree(object_store_t &store, const std::string &commit_id)
{
    const auto commit = read_commit(store, commit_id).value();
    CHECK(commit.page_log2 == k_extent_page_log2 && commit.height <= k_max_tree_height);
    tree_t t;
    t.height = commit.height;
    if (commit.height)
        walk_tree(store, format_hex64(commit.root_node_id), commit.height - 1u, commit.page_log2, t);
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
                CHECK(n(17) >= 3);
        }
        if (c.bytes == 4194304 && !full) {
            CHECK(n(11) == 2);
            if (policy == "hybrid")
                CHECK(n(13) > 0 && n(17) == n(13) - 1);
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

const layout_t layouts[] = {{"contiguous", 0, 0, false},      {"chunk_1k", 16, 16, false},
                            {"chunk_4k", 32, 32, false},      {"chunk_64k", 128, 128, false},
                            {"chunk_1m", 512, 512, false},    {"scaleoffset_64k", 128, 128, true}};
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

// Owned HDF5 handle, closed on unwind. close() is the checked normal-path close.
struct h5_guard_t {
    hid_t id{-1};
    herr_t (*closer)(hid_t);
    h5_guard_t(hid_t i, herr_t (*c)(hid_t)) : id(i), closer(c) {}
    h5_guard_t(const h5_guard_t &)            = delete;
    h5_guard_t &operator=(const h5_guard_t &) = delete;
    ~h5_guard_t()
    {
        if (id >= 0)
            closer(id);
    }
    operator hid_t() const { return id; }
    void close()
    {
        const hid_t i = id;
        id            = -1;
        CHECK(closer(i) >= 0);
    }
};

struct store_guard_t {
    os_store_t *&s;
    ~store_guard_t()
    {
        if (s)
            os_store_free(&s);
    }
};

// Unwind-only cleanup of a transaction (and the dataset opened through it) that is still live. The
// file id from os_open is borrowed from the transaction and is never closed here.
struct txn_guard_t {
    os_txn_t *&t;
    hid_t      d{-1};
    ~txn_guard_t()
    {
        if (!t)
            return;
        if (d >= 0)
            H5Dclose(d);
        os_info_t i;
        if (os_info(t, &i) == OS_OK && (i.state == OS_OPENING || i.state == OS_ACTIVE))
            os_close(t);
        if (os_info(t, &i) == OS_OK && (i.state == OS_READY || i.state == OS_CLOSED ||
                                        i.state == OS_ELIGIBLE || i.state == OS_FAILED))
            os_abort(t);
        os_free(&t);
    }
};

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
setup_layout(const fs::path &dir, const layout_t &l)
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
    h5_guard_t d(valid(H5Dcreate2(f, "data", H5T_STD_I32LE, space, H5P_DEFAULT, dcpl, H5P_DEFAULT)),
                 H5Dclose);
    std::vector<int32_t> v(size_t(layout_rows) * layout_cols);
    for (uint32_t r = 0; r < layout_rows; ++r)
        for (uint32_t c = 0; c < layout_cols; ++c)
            v[size_t(r) * layout_cols + c] = layout_original(r, c);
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
    os_info_t     info;
    auto          txn = begin(store, OS_COMMIT, pin, info);
    txn_guard_t   guard{txn};
    hid_t         file{};
    auto          d = open(txn, file);
    guard.d         = d;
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
    run_t                                  run;
    uint64_t                               base_storage{}, child_storage{}, parent_eof{}, commit_eof{};
    uint64_t                               transaction_ns{};
    tree_t                                 child;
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
    const auto  &l = a.l;
    const auto  &w = a.w;
    out.base_storage = setup_layout(dir, l);
    std::vector<int32_t> payload(size_t(w.rows) * w.cols); // built before the timed transaction
    for (uint32_t r = 0; r < w.rows; ++r)
        for (uint32_t c = 0; c < w.cols; ++c)
            payload[size_t(r) * w.cols + c] =
                w.compact ? layout_compact(w.row0 + r, w.col0 + c) : layout_wide(w.row0 + r, w.col0 + c);

    nt::trace()         = nt::trace_t{};
    nt::trace().enabled = true;
    auto       &run     = out.run;
    os_store_t *store{};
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
    auto  d = open(txn, file);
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
    out.transaction_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(steady::now() - started).count();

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

    auto local        = local_store_t::open({dir / "lineage", dir / "external", false}).value();
    out.parent_eof    = read_commit(*local, root).value().eof;
    out.commit_eof    = read_commit(*local, child).value().eof;
    out.child         = inspect_tree(*local, child);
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
    const uint64_t tile_logical = run.sum(logical, "tile", "H5Dread");
    const uint64_t post_logical = run.sum(logical, "post", "H5Dread");
    const uint64_t created      = created_bytes(run);
    auto           traffic_sum  = [&](const std::string &scope, const std::string &prefix) {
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
           "post_logical_bytes,post_get_calls,post_get_bytes,post_stat_calls,post_stat_bytes,transaction_ns\n";
    out << policy << ',' << l.name << ',' << w.name << ',' << l.filter() << ',' << layout_dataset_bytes << ','
        << l.chunk_rows << ',' << l.chunk_cols << ',' << l.chunk_bytes() << ',' << logical_calls << ','
        << logical_bytes << ',' << r.base_storage << ',' << r.child_storage << ',' << r.parent_eof << ','
        << r.commit_eof << ',' << r.child.height << ',' << r.child.tree_nodes << ',' << r.child.leaf_nodes << ','
        << r.child.native_extents << ',' << draw_r << ',' << meta_r << ',' << draw_w << ',' << meta_w;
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
    const std::string policy = map_policy();
    std::map<std::string, std::vector<std::string>> rows;
    for (const auto &c : {case_t{"contiguous", "tile_64k"}, case_t{"chunk_64k", "tile_64k"},
                          case_t{"scaleoffset_64k", "band_64k"}, case_t{"scaleoffset_64k", "full_compact"}}) {
        const auto        args = parse_layout({c.layout, c.workload});
        const std::string x = layout_csv(args), y = layout_csv(args);
        CHECK(without_time(x) == without_time(y));
        const auto v = layout_row(x, 48);
        CHECK(v[0] == policy && v[1] == c.layout && v[2] == c.workload);
        auto n = [&](size_t i) { return std::stoull(v.at(i)); };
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
                                    " (csv, amplification, trials, sweep, locality, scaling, layout, check)");
    check_amplification();
    check_trials();
    check_sweep();
    check_locality();
    check_scaling();
    check_layout();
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
                 "bench_native_traffic: %s\nusage: bench_native_traffic [csv|amplification|check]\n"
                 "       bench_native_traffic sweep BYTES aligned|shifted\n"
                 "       bench_native_traffic locality CASE\n"
                 "       bench_native_traffic scaling BYTES tail_4k|full_rewrite|demote_4k\n"
                 "       bench_native_traffic trials --measured N --warmup W\n"
                 "       bench_native_traffic layout LAYOUT WORKLOAD\n",
                 e.what());
    return 2;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "bench_native_traffic: %s\n", e.what());
    return 1;
}
