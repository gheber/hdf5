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
#include <sstream>
#include <stdexcept>
#include <string>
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
    auto    space = valid(H5Screate_simple(1, &n, nullptr));
    auto    d     = valid(H5Dcreate2(f, "data", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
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
    const char *policy = std::getenv("OBJSTORE_TEST_MAP");
    std::ostringstream out;
    out << "policy,scope,direction,logical_calls,logical_bytes,get_calls,get_bytes,put_calls,put_bytes,"
           "stat_calls,created_immutable_bytes,byte_amplification\n";
    out << std::setprecision(17);
    for (const std::string scope : {"base_full", "base_slab", "update", "new_full", "new_slab", "old_full",
                                    "old_slab"}) {
        const bool write = scope == "update";
        cell_t     app, gets, puts;
        uint64_t   stats = 0;
        for (const auto &[key, c] : run.cells) {
            const auto &[index, kind, name] = key;
            const auto &phase = run.phases[index];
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

    const auto *map = std::getenv("OBJSTORE_TEST_MAP");
    const std::string policy = map && !std::strcmp(map, "hybrid") ? "hybrid" : "fixed";
    std::istringstream rows(amplification_csv(sample));
    std::string line;
    CHECK(std::getline(rows, line));
    for (const char *expected : {",base_full,read,1,8,2,12,1,3,0,0,1.5", ",base_slab,read,1,0,1,9,0,0,0,0,",
                                 ",update,write,2,8,3,16,4,20,2,14,2.5", ",new_full,read,1,4,0,0,0,0,0,0,0",
                                 ",new_slab,read,1,2,0,0,0,0,0,0,0", ",old_full,read,1,16,0,0,0,0,0,0,0",
                                 ",old_slab,read,1,1,0,0,0,0,0,0,0"})
        CHECK(std::getline(rows, line) && line == policy + expected);
    CHECK(!std::getline(rows, line));
}

// M7.9b.1 uses a single logical write in a fresh six MiB contiguous dataset.
constexpr hsize_t sweep_elements = 6 * k_extent_bytes / word;
constexpr unsigned sweep_sizes[] = {4, 64, 512, 1024, 2048, 4096, 8192, 16384, 65536, 262144, 1048576, 4194304};

struct sweep_t {
    unsigned bytes{}, shift{};
    haddr_t  offset{}, address{};
    uint64_t extents{}, transaction_ns{};

    hsize_t start() const { return (address - offset) / word; }
};

void
verify_sweep(run_t &run, os_store_t *store, const std::string &pin, const sweep_t &s, bool child)
{
    run.enter(child ? "post" : "parent");
    os_info_t info;
    auto txn = begin(store, OS_COMMIT, pin, info);
    hid_t file{};
    auto d = open(txn, file);
    CHECK(pin == info.pin && H5Dget_offset(d) == s.offset);
    auto space = valid(H5Dget_space(d));
    CHECK(H5Sget_simple_extent_npoints(space) == static_cast<hssize_t>(sweep_elements));
    CHECK(H5Sclose(space) >= 0);
    std::vector<int32_t> data(sweep_elements);
    slab_io(run, d, 0, sweep_elements, data, false);
    for (hsize_t i = 0; i < sweep_elements; ++i) {
        const bool changed = child && i >= s.start() && i < s.start() + s.bytes / word;
        CHECK(data[i] == (changed ? -int32_t(i) - 1 : original(i)));
    }
    CHECK(H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
}

run_t
run_once(sweep_t *s = nullptr)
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

    const auto offset = setup(dir, s ? sweep_elements : elements);
    std::vector<int32_t> payload;
    if (s) {
        s->offset = offset;
        s->address = ((offset + k_extent_bytes - 1) / k_extent_bytes) * k_extent_bytes + s->shift;
        CHECK(offset % word == 0 && s->start() + s->bytes / word <= sweep_elements);
        payload.resize(s->bytes / word);
        for (size_t i = 0; i < payload.size(); ++i)
            payload[i] = -int32_t(s->start() + i) - 1;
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
    auto txn = begin(store, OS_UPDATE, "main", info);
    CHECK(root == info.pin);
    run.enter("update_open");
    hid_t file{};
    auto  d = open(txn, file);
    run.enter("update_write");
    if (s) {
        CHECK(H5Dget_offset(d) == offset);
        slab_io(run, d, s->start(), payload.size(), payload, true);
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
        s->transaction_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(steady::now() - started).count();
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
        auto local = local_store_t::open({dir / "lineage", dir / "external", false}).value();
        auto commit = read_commit(*local, child).value();
        CHECK(commit.height == 2 && commit.page_log2 == k_extent_page_log2);
        auto node = read_node_with_extents(*local, format_hex64(commit.root_node_id), commit.page_log2).value();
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

std::string
sweep_csv(sweep_t s)
{
    const char *map = std::getenv("OBJSTORE_TEST_MAP");
    const std::string policy = map ? map : "fixed";
    if (policy != "fixed" && policy != "hybrid")
        throw std::invalid_argument("OBJSTORE_TEST_MAP must be fixed or hybrid");
    const auto run = run_once(&s);
    const auto first = s.address >> k_extent_page_log2;
    const auto last = (s.address + s.bytes - 1) >> k_extent_page_log2;
    CHECK(run.sum(logical, "update_write", "H5Dwrite") == s.bytes);
    CHECK(run.sum(logical, "update_write", "H5Dwrite", false) == 1);
    CHECK(policy == "hybrid" || !s.extents);
    uint64_t created = 0;
    for (const auto &[key, c] : run.cells) {
        const auto &[index, kind, name] = key;
        if (kind == store && name.starts_with("put_")) {
            CHECK(run.phases[index].starts_with("update_"));
            created += c.stored;
        }
    }
    CHECK(run.total(store, "put_immutable_pack") && run.total(store, "put_immutable_node"));
    CHECK(run.total(store, "put_immutable_commit") == 1 && run.total(store, "put_ref") == 1);
    std::ostringstream out;
    out << "policy,alignment,dataset_offset,start_element,file_address,first_page,last_page,pages,logical_bytes,"
           "update_get_calls,update_get_bytes,update_put_calls,update_put_bytes,update_stat_calls,update_stat_bytes,"
           "created_immutable_bytes,pack_calls,pack_bytes,node_calls,node_bytes,commit_calls,commit_bytes,"
           "ref_calls,ref_bytes,native_extents,post_logical_bytes,post_get_calls,post_get_bytes,post_stat_calls,"
           "post_stat_bytes,transaction_ns\n";
    out << policy << ',' << (s.shift ? "shifted" : "aligned") << ',' << s.offset << ',' << s.start() << ','
        << s.address << ',' << first << ',' << last << ',' << last - first + 1 << ',' << s.bytes;
    auto traffic = [&](const std::string &scope, const std::string &prefix) {
        uint64_t calls = 0, bytes = 0;
        for (const auto &phase : run.phases)
            if (phase.starts_with(scope)) {
                calls += run.sum_any(store, phase, prefix);
                bytes += run.sum_prefix(store, phase, prefix);
            }
        out << ',' << calls << ',' << bytes;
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

struct stats_t {
    uint64_t count{}, min{}, median{}, p95{}, max{};
    bool operator==(const stats_t &) const = default;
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
        const bool aligned = !std::strcmp(alignment, "aligned");
        std::istringstream csv(sweep_csv(parse_sweep({"1048576", alignment})));
        std::string header, row;
        CHECK(std::getline(csv, header) && std::getline(csv, row));
        CHECK(std::count(header.begin(), header.end(), ',') == 30);
        std::istringstream fields(row);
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
check_trials()
{
    auto st = [](std::vector<uint64_t> v) { return summarize(std::move(v)); };
    // Known answers, unsorted input on purpose.
    CHECK((st({5, 1, 3, 2, 4}) == stats_t{5, 1, 3, 5, 5}));
    CHECK((st({4, 1, 3, 2}) == stats_t{4, 1, 2, 4, 4}));          // even: floor((2+3)/2)
    CHECK((st({7}) == stats_t{1, 7, 7, 7, 7}));
    CHECK((st({9, 9, 9}) == stats_t{3, 9, 9, 9, 9}));
    CHECK((st({10, 20}) == stats_t{2, 10, 15, 20, 20}));
    std::vector<uint64_t> seq;
    for (uint64_t i = 20; i >= 1; --i)
        seq.push_back(i);
    CHECK((st(seq) == stats_t{20, 1, 10, 19, 20}));               // rank ceil(19.0) = 19
    seq.push_back(21);
    CHECK((st(seq) == stats_t{21, 1, 11, 20, 21}));               // rank ceil(19.95) = 20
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
    const std::string mode = argc > 1 ? argv[1] : "csv";
    const std::vector<std::string> rest(argv + std::min(argc, 2), argv + argc);
    if (mode == "sweep") {
        std::cout << sweep_csv(parse_sweep(rest));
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
        throw std::invalid_argument("unknown mode " + mode + " (csv, amplification, trials, sweep, check)");
    check_amplification();
    check_trials();
    check_sweep();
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
                 "       bench_native_traffic trials --measured N --warmup W\n",
                 e.what());
    return 2;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "bench_native_traffic: %s\n", e.what());
    return 1;
}
